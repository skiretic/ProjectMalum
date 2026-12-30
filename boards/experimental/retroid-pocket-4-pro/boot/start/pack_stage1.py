#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the first stage and put it into the boot image of the Linux that is on the device, in front of that Linux.

  pack_stage1.py --boot-image boot_a.img --partition NUMBER -o new.img     what the bootloader starts
  pack_stage1.py --start-macos -o start_macos                              start.c, which does the same from Linux with kexec
  pack_stage1.py --linux Image --partition NUMBER -o new.img [--qemu N]    a plain image for kexec, or for QEMU with a card
                                                                           of N sectors in RAM

The new boot image differs from the old one in its kernel and in the size and checksum in its header. The kernel is the old
Linux with its first instruction changed, and the first stage behind the memory that Linux uses. The first stage puts the
instruction back. Nothing is flashed here: that is a separate step, and only with a verified copy of what is on the device.
"""
from __future__ import annotations

import argparse
import hashlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
KEXT = HERE.parents[1] / "kext"
sys.path.insert(0, str(KEXT))
import build_mt6893_kext as mt  # noqa: E402

PAGE, ALIGN = 2048, 0x10000
LK_ROOM = 0x7C00000  # what the bootloader reserves for the unpacked kernel, at 0x40080000
LK_LIMIT = 25 << 20  # kernel and RAM disk, packed: it stops at 26 MiB
CONFIG_MAGIC = 0x31454741545334


# With the MMU off all memory is of the Device type. There these abort or are undefined: exclusive and atomic instructions, dc zva and
# its kin, memory copy and set instructions, memory tags. Unaligned accesses abort too: -mstrict-align, and a run with SCTLR_EL1.A set.
NEEDS_MMU = re.compile(r"(ld|st)a?l?x[rp][bh]?|(cas|swp)p?t?a?l?[bh]?|(ld|st)t?(add|clr|eor|set|[su]max|[su]min)p?a?l?[bh]?|rcws?\w+|"
                       r"(ld|st)64b\w*|(cpyf?|setg?)[pme]\w*|stz?2?gm?|stgp|ldgm?|dc (g?z?va|gva|gzva)|<unknown>")


def tool(name: str) -> str:
    found = shutil.which(name) or shutil.which(name, path="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin")
    if not found:
        raise SystemExit(f"{name} not found")
    return found


def needs_mmu(elf: Path) -> list[str]:
    """The instructions of a program that must not run with the MMU off, each with its address and function."""
    text = subprocess.run([tool("llvm-objdump"), "-d", "--no-show-raw-insn", "--mattr=+all", str(elf)], check=True, capture_output=True, text=True).stdout
    found, function, count = [], "", 0
    for line in text.splitlines():
        if m := re.fullmatch(r"[0-9a-f]+ <(.*)>:", line):
            function = m[1]
        elif m := re.match(r"\s*([0-9a-f]+):\s+(\S+)\s*(\S*)", line):
            count += 1
            what = f"{m[2]} {m[3].rstrip(',')}" if m[2] == "dc" else m[2]
            if NEEDS_MMU.fullmatch(what):
                found.append(f"{m[1]} {function}: {what}")
    if not count:
        raise SystemExit("BUG: nothing disassembled")
    return found


def build(partition: str, qemu: int = 0, record: bool = False) -> bytes:
    guid = str(uuid.UUID(partition)).upper()
    with tempfile.TemporaryDirectory() as td:
        out = Path(td)
        subprocess.run([sys.executable, str(mt.ROOT / "core/kext/gen_vma2_kpi.py"), "--out-dir", td, "--synthetic"], check=True, stdout=subprocess.DEVNULL)
        pic = [f for f in mt.CXXFLAGS if f not in ("-fno-pic", "-fno-pie")] + ["-fpie", "-Os", "-fvisibility=hidden"]
        plain = [f for f in pic if f not in ("-std=c++20", "-nostdinc++", "-fno-rtti", "-fno-threadsafe-statics", "-fno-use-cxa-atexit",
                                             "-mgeneral-regs-only", "-mcpu=cortex-a55")]
        defines = [f'-DSTORE_GUID="{guid}"', *(["-DQEMU=1", f"-DQEMU_SECTORS={qemu}ULL"] if qemu else []), *(["-DRECORD=1"] if record else [])]
        clang, objects = tool("clang"), []
        jobs = [([clang, *plain, "-std=gnu11", "-mcpu=cortex-a55+crypto", *defines], "stage1.c"),
                ([clang, "--target=aarch64-none-elf"], "stage1.S")]
        if not qemu:
            jobs.append(([clang, *pic, *(f"-I{folder}" for folder in mt.BOARD.folders), f"-I{out}", "-Wno-unused-function", "-Wno-unused-const-variable", *defines], "bare.cpp"))
        for command, name in jobs:
            objects.append(str(out / (name + ".o")))
            subprocess.run([*command, "-c", str(HERE / name), "-o", objects[-1]], check=True)
        elf, raw = out / "stage1.elf", out / "stage1.bin"
        subprocess.run([tool("ld.lld"), "-pie", "--no-dynamic-linker", "--gc-sections", "-z", "notext", "--apply-dynamic-relocs", "-T",
                        str(HERE / "stage1.ld"), *objects, "-o", str(elf)], check=True)
        if bad := needs_mmu(elf):
            raise SystemExit("BUG: not possible with the MMU off:\n" + "\n".join(bad))
        subprocess.run([tool("llvm-objcopy"), "-O", "binary", "--set-section-flags", ".bss=alloc,load,contents", str(elf), str(raw)], check=True)
        return raw.read_bytes()


def build_start_macos() -> bytes:
    with tempfile.TemporaryDirectory() as td:
        out = Path(td) / "start_macos"
        linker = tool("ld.lld")
        subprocess.run([tool("clang"), "--target=aarch64-linux-gnu", "-std=gnu11", "-Os", "-Wall", "-Wextra", "-Werror", "-ffreestanding",
                        "-fno-stack-protector", "-fno-builtin", "-c", str(HERE / "start.c"), "-o", str(out) + ".o"], check=True)
        subprocess.run([linker, "-static", "-z", "max-page-size=4096", str(out) + ".o", "-o", str(out)], check=True)
        return out.read_bytes()


def join(linux: bytes, stage: bytes) -> bytes:
    """Linux, room for the memory that it clears, the first stage."""
    if linux[0x38:0x3C] != b"ARM\x64":
        raise SystemExit("this is not an arm64 Linux image")
    text_offset, needs, _ = struct.unpack_from("<QQQ", linux, 8)
    if text_offset or not len(linux) <= needs < LK_ROOM:
        raise SystemExit(f"unexpected Linux image: offset {text_offset:#x}, {needs:#x} bytes")
    at = (needs + ALIGN - 1) // ALIGN * ALIGN
    config = stage.index(struct.pack("<Q", CONFIG_MAGIC))
    if stage.find(struct.pack("<Q", CONFIG_MAGIC), config + 1) >= 0:
        raise SystemExit("BUG: two places for the configuration")
    stage = stage[:config + 8] + struct.pack("<QQ", at, struct.unpack_from("<I", linux)[0]) + stage[config + 24:]
    whole = bytearray(linux + bytes(at - len(linux)) + stage)
    if len(whole) > LK_ROOM:
        raise SystemExit("too large for the bootloader")
    struct.pack_into("<I", whole, 0, 0x14000000 | at // 4)  # b first stage
    struct.pack_into("<Q", whole, 16, len(whole))           # for kexec: the memory that the image needs
    return bytes(whole)


def pad(data: bytes) -> bytes:
    return data + bytes(-len(data) % PAGE)


def parts(boot: bytes) -> tuple[bytes, bytes, bytes]:
    """Kernel, RAM disk and device tree of a boot image, version 2, as the bootloader wants it."""
    magic, ksize, _, rsize, _, second, _, _, page, version = struct.unpack_from("<8s9I", boot)
    recovery, _, header, dsize = struct.unpack_from("<IQII", boot, 1632)
    if magic != b"ANDROID!" or (page, version, header, second, recovery) != (PAGE, 2, 1660, 0, 0):
        raise SystemExit("not a boot image as expected (Android, version 2, pages of 2048 bytes)")
    at, found = PAGE, []
    for size in (ksize, rsize, dsize):
        found.append(boot[at:at + size])
        at += (size + PAGE - 1) // PAGE * PAGE
    if at > len(boot) or not all(found):
        raise SystemExit("the boot image is cut off")
    return found[0], found[1], found[2]


def new_boot_image(boot: bytes, stage: bytes) -> bytes:
    kernel, ramdisk, tree = parts(boot)
    if kernel[:4] != b"\x1f\x8b\x08\0":
        raise SystemExit("the kernel is not packed with gzip as the bootloader wants it")
    whole = join(zlib.decompressobj(31).decompress(kernel), stage)
    pack = zlib.compressobj(9, zlib.DEFLATED, 31)
    packed = pack.compress(whole) + pack.flush()
    if packed[:4] != b"\x1f\x8b\x08\0" or zlib.decompressobj(31).decompress(packed) != whole:
        raise SystemExit("BUG: packing")
    if len(packed) + len(ramdisk) > LK_LIMIT:
        raise SystemExit(f"{len(packed) + len(ramdisk)} bytes: the bootloader would stop")
    header = bytearray(boot[:PAGE])
    struct.pack_into("<I", header, 8, len(packed))
    sha = hashlib.sha1()  # over each part and its size, as mkbootimg does; the bootloader does not look at it
    for part in (packed, ramdisk, b"", b"", tree):
        sha.update(part + struct.pack("<I", len(part)))
    header[576:608] = sha.digest().ljust(32, b"\0")
    return bytes(header) + pad(packed) + pad(ramdisk) + pad(tree)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    source = ap.add_mutually_exclusive_group(required=True)
    source.add_argument("--boot-image", type=Path)
    source.add_argument("--linux", type=Path)
    source.add_argument("--start-macos", action="store_true")
    ap.add_argument("--partition", help="its number in the partition table, all of it")
    ap.add_argument("--qemu", type=int, default=0)
    ap.add_argument("--record", action="store_true", help="only write down what the bootloader left, then start Linux")
    ap.add_argument("-o", "--output", type=Path, required=True)
    a = ap.parse_args()
    if a.start_macos:
        a.output.write_bytes(data := build_start_macos())
        a.output.chmod(0o755)
        print(f"{a.output}: {len(data)} bytes, SHA-256 {hashlib.sha256(data).hexdigest()}")
        return 0
    if not a.partition:
        ap.error("--partition is needed")
    if a.qemu and (a.boot_image or a.record):
        ap.error("--qemu needs --linux, and does not go with --record")
    stage = build(a.partition, a.qemu, a.record)
    data = new_boot_image(a.boot_image.read_bytes(), stage) if a.boot_image else join(a.linux.read_bytes(), stage)
    a.output.write_bytes(data)
    print(f"{a.output}: {len(data)} bytes, first stage {len(stage)}, SHA-256 {hashlib.sha256(data).hexdigest()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

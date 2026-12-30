#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# The device tree's entries, the boot arguments and ROOT_MATCH_SYSTEM follow Malum's
# boards/raspberry-pi-5/boot/malum_pack.py (cam396 and Jeff Geerling, MIT), the interrupt controller's entries the
# ROCK 5B port's malum_pack_rk3588.py by Sven Guenther (0x6e3078, MIT).
"""Pack an EL1-only 26C91 kernel and its boot data into an arm64 Image that Linux starts with kexec.

usage: pack.py --kernel KC --trustcache TC... [--ramdisk RD | --root system] [--target mt6893|qemu|qemu-disk|qemu-ufs] --out IMAGE
"""
from __future__ import annotations

import argparse
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from dataclasses import dataclass, replace
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
sys.path[:0] = [str(ROOT / folder) for folder in ("core/kernel", "boards/raspberry-pi-5/boot")]
import el1_only
from appledt import DeviceTree
from nvram import NVRAMBootSpec, empty_bank
from trustcache_merge import merge_trustcaches, unwrap_trustcache

ROOT_MATCH_SYSTEM = (
    b"<dict><key>IOProviderClass</key><string>AppleAPFSVolume</string><key>IOPropertyMatch</key>"
    b"<dict><key>Role</key><array><string>System</string></array></dict></dict>\x00"
)
VIRT_BASE, KC_VIRT = 0xFFFFFE0006F04000, 0xFFFFFE0007004000
KERNEL_ENTRY = 0xFFFFFE0009F08480
RAM_H = (Path(__file__).resolve().parent / "ram.h").read_text()
RAM = {name: int(value, 16) for name, value in re.findall(r"#define (\w+) (0x[0-9a-f]+)UL", RAM_H)}
HOLES = [(int(a, 16), int(b, 16)) for a, b in re.findall(r"X\((0x[0-9a-f]+),[\s\\]*(0x[0-9a-f]+)\)", RAM_H)]
if len(HOLES) != len(re.findall(r"\bX\(0x", RAM_H)):
    raise ValueError("ram.h: a reserved area that this program cannot read")
PANIC_SIZE = 0x100000
DRAM = (0x40000000, 0x200000000)
# First address, size, and the end of what the kernel maps for its start (ram.c), which has to come before the first hole.
# PHYS_BASE needs VIRT_BASE's 32 MiB offset. "small" is one piece without a hole, for the large RAM disk.
LAYOUTS = {"all": (RAM["RAM_BASE"], RAM["RAM_END"] - RAM["RAM_BASE"], 0x5E000000),
           "small": (0x140F04000, 0xB8000000, 0x1F8000000)}


# From the ROCK 5B port's malum_pack_rk3588.py (pull request 57 of Project Malum) by Sven Guenther (0x6e3078, MIT).
def parse_macho_vm_span(kc: bytes) -> int:
    """Return the exact VM span (max(vmaddr + vmsize) - KC_VIRT) from Mach-O LC_SEGMENT_64."""
    if len(kc) < 32:
        raise ValueError("kernelcache too small to contain Mach-O header")
    magic, cputype, _, _, ncmds, _, _, _ = struct.unpack_from("<8I", kc, 0)
    if magic != 0xFEEDFACF or cputype != 0x0100000C:
        raise ValueError(f"not an arm64 Mach-O kernelcache (magic={magic:#x}, cputype={cputype:#x})")
    p = 32
    max_end = KC_VIRT
    found = False
    for _ in range(ncmds):
        if p + 8 > len(kc):
            raise ValueError("truncated Mach-O load commands")
        cmd, cmdsize = struct.unpack_from("<2I", kc, p)
        if cmdsize < 8 or p + cmdsize > len(kc):
            raise ValueError("invalid Mach-O load command size")
        if cmd == 0x19:  # LC_SEGMENT_64
            if cmdsize < 72:
                raise ValueError("truncated LC_SEGMENT_64")
            name, vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<16s4Q", kc, p + 8)
            seg = name.rstrip(b"\0").decode("latin1")
            if vmaddr < KC_VIRT:
                raise ValueError(f"segment {seg} vmaddr {vmaddr:#x} < KC_VIRT {KC_VIRT:#x}")
            if filesize and fileoff != vmaddr - KC_VIRT:
                raise ValueError(
                    f"segment {seg} fileoff {fileoff:#x} != vmaddr - KC_VIRT {vmaddr - KC_VIRT:#x}"
                )
            if fileoff + filesize > len(kc):
                raise ValueError(f"segment {seg} exceeds kernelcache file length")
            end = vmaddr + vmsize
            if end > max_end:
                max_end = end
            found = True
        p += cmdsize
    if not found:
        raise ValueError("kernelcache contains no LC_SEGMENT_64 commands")
    return max(max_end - KC_VIRT, len(kc))


def use_layout(name: str) -> None:
    global PHYS_BASE, MEM_SIZE, EARLY_MAP, KC_PA, DT_PA, BA_PA, RD_PA
    PHYS_BASE, MEM_SIZE, early_end = LAYOUTS[name]
    KC_PA = PHYS_BASE + KC_VIRT - VIRT_BASE
    # _start takes 1 MiB off for the start of the kernelcache and maps blocks of 32 MiB from its block on.
    EARLY_MAP = early_end - (KC_PA & ~0x1FFFFFF) + KC_PA - PHYS_BASE
    DT_PA, BA_PA, RD_PA = (PHYS_BASE + at for at in (0x52FC000, 0x537C000, 0x54FC000))


use_layout("all")


def usable_ram() -> list[tuple[int, int]]:
    """The pieces of macOS's memory between the holes, without the panic area."""
    at, end, out = PHYS_BASE, PHYS_BASE + MEM_SIZE - PANIC_SIZE, []
    for first, after in HOLES:
        if after <= at or first >= end:
            continue
        if first > at:
            out.append((at, first - at))
        at = after
    return out + [(at, end - at)] * (at < end)


# Tail of the megabyte that the Linux device tree reserves for ramoops. A hole in macOS's memory.
LOG_PA, LOG_SIZE = 0x2000E0000, 0x14000
TRACE_SIZE = 0x4000  # after the console: the monitor core's copy of trace.S's records
TRACE_VA = 0xFFFFFE000AD8E000  # el1_only.py TRACE_RING_VA
# Outside macOS's memory: a driver maps the clock's page as a device, and the kernel must not know it as RAM.
RTC_PA, RTC_SIZE = RAM["RAM_LOW"], 0x4000
# The middle one of the bootloader's three framebuffers. The device's Linux device tree reserves them, so neither Linux
# nor macOS puts anything there. The bootloader clears it at a reset.
PANEL_PA, PANEL_SIZE = 0x7E7A0000, 0x3F0000
PICTURE_SIZE = 5376 * 750  # screen.h: the landscape picture that the kernel draws and screen.c copies to the panel
SCREENS = ("off", "pattern", "console", "portrait")  # loader.c SCREEN_*
# All three framebuffers, for the desktop: drivers/experimental/mt6893/mt6893_display.cpp flips between the other two.
FBS_PA, FBS_SIZE = 0x7E3B0000, 0xBD0000
DISP_SIZE = 0x4000  # OVL0, OVL0_2L, one more, RDMA0
QEMU_DISP_PA = 0x7EFC0000  # where the QEMU build keeps display registers: RAM behind the framebuffers
QEMU_GPU_PA = 0x7EFC8000  # and where tests/g77/qemu_gpu.cpp answers for the GPU
QEMU_WDT_PA = 0x2000FC000  # where the QEMU build writes instead of watchdog registers
TESTS = {"none": 0, "hang": 1, "panic": 2, "panic-console": 3}  # ramlog.h RL_TEST_*
MSI_TYPER = 0x80000000 | 1000 << 16 | 8  # drivers/experimental/mt6893/mt6893_usb.cpp kMsiTyper
LOG_MAGIC = 0x474F4C3339383654
CORES_PA = 0x2000FD000  # cores.h, 0x1a00 bytes
MAX_CORES = 8
RADIO_PA, RADIO_MAX = RAM["RAM_LOW"] + 0x100000, 0x800000  # DRAM below macOS's: the radios' private files, for the kext
CORE_REG = 0xC04E0000  # marks the "reg" of a cpu node until its address is known
DOWNLOADS = Path(os.environ.get("MALUM_DOWNLOADS_DIR", "build/downloads/macos27-27.3.1-26C91"))


@dataclass(frozen=True)
class Target:
    timer_hz: int
    io_base: int
    # Distributor, size, redistributors, size: 0x20000 for each core that exists (QEMU: device_tree() sets it). AppleARMGICv3 looks for its
    # core in the whole window, and the ID register of an empty frame reads as 0, which is core 0, or aborts.
    gic: tuple[int, int, int, int]
    defines: tuple[str, ...]
    monitor: tuple[str, ...]  # second core, for --trace
    psci_smc: bool = True
    mpidr_shift: int = 8  # core N is MPIDR N << this
    clock_sram: int = 0  # requests to the CPU clock firmware, cores.h
    msdc1: tuple[int, int, int, int] | None = None  # microSD: controller, size, top registers, size
    connsys: bool = False  # the radio subsystem, for drivers/experimental/mt6635/mt6893_connsys.cpp
    xhci: int | None = None  # the USB port's controller, for --usb
    display: tuple[int, int | None] = (QEMU_DISP_PA, None)  # registers, interrupt (None: no hardware)
    ufs: tuple[int, int, int] | None = None  # controller, size, interrupt
    pad: tuple[str, int, int] | None = None  # the gamepad: node, UART, its interrupt
    polled: tuple[tuple[str, int], ...] = ()  # touchscreen, volume keys, backlight: node, registers; no interrupt
    # registers, size, interrupts (GPU, MMU, jobs), for --gpu; without interrupts: a simulated one
    gpu: tuple[int, int, tuple[int, ...]] = (QEMU_GPU_PA, 0x1000, ())
    safety: bool = False  # the boot-arg malum_safety is given: watch temperature and battery, drive the fan
    pcie: tuple[int, int, int, int, int, int] | None = None  # ECAM, size, memory window, size, MSI frame, its first interrupt


TARGETS = {
    "mt6893": Target(13_000_000, 0x0C000000, (0x0C000000, 0x40000, 0x0C040000, 0x100000),
                     ("-DWDT_PA=0x10007000UL", "-DGICD_PA=0x0C000000UL", "-DGICR_PA=0x0C040000UL",
                      "-DDISP_PA=0x14000000UL", "-DGCE_PA=0x10228000UL", "-DPWM_PA=0x1100E000UL",
                      "-DXHCI_PA=0x11200000UL", "-DIPPC_PA=0x11203E00UL", "-DINFRA_PA=0x10001000UL",
                      "-DTOPCK_PA=0x10000000UL", "-DUFS_PA=0x11270000UL"),
                     ('-DPSCI="smc"', "-DMONITOR_MPIDR=0x100UL"), clock_sram=0x0011BC00,
                     msdc1=(0x11240000, 0x1000, 0x11E10000, 0x1000), connsys=True, xhci=0x11200000,
                     ufs=(0x11270000, 0x2300, 137),
                     pad=("mt6893-pad", 0x11003000, 32 + 110),
                     display=(0x14000000, 32 + 255), polled=(("mt6893-touch", 0x11015000), ("mt6893-keys", 0x10010000), ("mt6893-backlight", 0x1100E000)),
                     gpu=(0x13000000, 0x4000, (32 + 362, 32 + 363, 32 + 364))),
    "qemu": Target(62_500_000, 0x08000000, (0x08000000, 0x10000, 0x080A0000, 0),
                   (f"-DWDT_PA={QEMU_WDT_PA:#x}UL",),
                   ('-DPSCI="hvc"', "-DMONITOR_MPIDR=1UL"), psci_smc=False, mpidr_shift=0),
}
# For a virtio-blk-pci disk: -M virt,secure=on,gic-version=3,msi=gicv2m,highmem-ecam=off. The plain target keeps PCIe out, as on
# the device.
PAD_TEST = ("mt6893-pad-test", 0x09000000, 32 + 1)  # QEMU's PL011, for --pad-test; it also carries touches and volume keys
POLLED_TEST = (("mt6893-touch-test", 0x09000000), ("mt6893-keys-test", 0x09000000), ("mt6893-backlight-test", 0x09000000))
TARGETS["qemu-disk"] = replace(TARGETS["qemu"], pcie=(0x3F000000, 0x01000000, 0x10000000, 0x2EFF0000, 0x08020000, 80))
# For -device ufs,addr=1: -M virt,secure=on,gic-version=3,highmem-ecam=off. The loader gives the controller its address, and macOS
# finds it as on the device, without PCIe.
TARGETS["qemu-ufs"] = replace(TARGETS["qemu"], ufs=(0x10000000, 0x1000, 36), defines=(
    *TARGETS["qemu"].defines, "-DUFS_PA=0x10000000UL", "-DUFS_PCI_CONFIG=0x3F008000UL"))


def check_usb_frame(kc: bytes, va: int) -> int:
    """The MSI page that --usb names must be in this kernelcache: usb.json may come from another build of the kext."""
    at = va - KC_VIRT
    if va % 0x1000 or not 0 <= at <= len(kc) - 0x1000 or kc[at:at + 0x1000] != struct.pack("<3I", 0, 0, MSI_TYPER).ljust(0x1000, b"\0"):
        raise SystemExit(f"the kernelcache has no USB interrupt page at {va:#x}: --usb needs the usb.json of its own build")
    return va


# drivers/experimental/mt6635/mt6893_radio_files.hpp, enum File
RADIO_FILES = ("soc3_0_ram_wmmcu_1a_1_hdr.bin", "soc3_0_ram_wifi_1a_1_hdr.bin", "soc3_0_patch_wmmcu_1a_1_hdr.bin",
               "WIFI_RAM_CODE_soc3_0_1a_1.bin", "soc3_0_ram_mcu_1a_1_hdr.bin", "soc3_0_ram_bt_1a_1_hdr.bin",
               "WIFI", "BT_Addr")


def radio_package(directory: Path) -> bytes:
    """The firmware and calibration files of the owner's device in one block. What is missing is left
    out, and the kext says what it lacks."""
    found = []
    for kind, name in enumerate(RADIO_FILES, 1):
        if (directory / name).is_file():
            found.append((kind, (directory / name).read_bytes()))
        else:
            print(f"[PACK] radio files: no {name}")
    at = 16 + 16 * len(found)
    table, body = b"", b""
    for kind, data in found:
        table += struct.pack("<4I", kind, at + len(body), len(data), zlib.crc32(data))
        body += data + bytes(-len(data) % 16)
    total = at + len(body)
    if not found or total > RADIO_MAX:
        raise SystemExit(f"{directory} has no usable radio files")
    return struct.pack("<8s2I", b"MRADIO01", len(found), total) + table + body


def speaker_tuning(path: Path) -> bytes:
    """The vendor's settings of the speaker amplifiers, register and value for each write. Another set may destroy the
    speakers, so only the known one passes, here and in drivers/experimental/mt6893/mt6893_i2c.cpp."""
    data = path.read_bytes()
    header = (ROOT / "drivers/experimental/mt6893/mt6893_i2c.hpp").read_text()
    known = re.search(r"kTuningHash = 0x([0-9A-Fa-f]{16})ull;", header)
    digest = 0xCBF29CE484222325
    for byte in data:
        digest = (digest ^ byte) * 0x100000001B3 & (1 << 64) - 1
    if not known or len(data) != 66 or digest != int(known[1], 16):
        raise SystemExit(f"{path} is not the known set of speaker settings")
    return data


def device_tree(raw: bytes, t: Target, cores: int, tc_size: int, rd_size: int, root_system: bool = False,
                usb_frame_va: int | None = None, *, display: bool = False, gpu: bool = False, radio_size: int = 0,
                tuning: bytes = b"", heat: bool = False) -> bytes:
    dt = DeviceTree(raw)
    dt.resolve_placeholders()
    managed = MEM_SIZE - PANIC_SIZE
    chosen, io = "/device-tree/chosen", "/device-tree/arm-io"
    dt.set_u32("/device-tree", "clock-frequency", t.timer_hz)
    dt.set("/device-tree", "platform-name", b"vma2macos\0")
    dt.put_u64(chosen, "dram-base", DRAM[0])  # what the machine has, not what macOS gets
    dt.put_u64(chosen, "dram-size", DRAM[1])
    dt.put(chosen, "random-seed", os.urandom(256))
    dt.put(chosen, "protected-data-access", bytes(4))
    dt.put(chosen, "sepfw-load-at-boot", bytes(4))
    for name in ("has-xart", "force-sep-nonce"):
        dt.nodes.get("/device-tree/defaults", {}).pop(name, None)
    dt.nodes.get("/device-tree/filesystems-props", {}).pop("isc_size", None)
    bank = empty_bank(NVRAMBootSpec(format="chrp-v2", bank_size=0x4000, bank_count=1, common_end=0x2000))
    dt.put(chosen, "nvram-proxy-data", bank)
    dt.put(chosen, "malum-nvram-bank", bank)  # the kernel removes the other one; core/kext/nvram_controller.cpp uses this
    for name, value in (("nvram-bank-size", 0x4000), ("nvram-bank-count", 1), ("nvram-current-bank", 0),
                        ("nvram-total-size", 0x4000), ("embedded-panic-log-size", PANIC_SIZE)):
        dt.put(chosen, name, struct.pack("<I", value))
    dt.set("/device-tree/memory", "reg", struct.pack("<QQ", PHYS_BASE, managed))
    dt.put(chosen, "malum-ram", b"".join(struct.pack("<QQ", *piece) for piece in usable_ram()))  # mt6893_ram.cpp
    dt.set("/device-tree/pram", "reg", struct.pack("<QQ", PHYS_BASE + managed, PANIC_SIZE))
    dt.put(chosen + "/memory-map", "TrustCache", struct.pack("<QQ", PHYS_BASE, tc_size))
    if rd_size:
        dt.put(chosen + "/memory-map", "RAMDisk", struct.pack("<QQ", RD_PA, rd_size))
    if root_system:  # the volume with the System role: the numbers of the disk's two containers vary
        dt.put(chosen, "root-matching", ROOT_MATCH_SYSTEM)

    def drop(path: str) -> None:
        parent = path.rsplit("/", 1)[0]
        if path in dt.nodes and path in dt.children.get(parent, []):
            dt.children[parent].remove(path)
            del dt.nodes[path]

    for i in range(32):
        cpu = f"/device-tree/cpus/cpu{i}"
        if i >= cores:
            drop(cpu)
            continue
        dt.set(cpu, "reg", struct.pack("<I", CORE_REG + i))  # cores.c fills in which core this is
        dt.set(cpu, "state", b"waiting\0" if i else b"running\0")
        for name in ("timebase-frequency", "clock-frequency", "fixed-frequency"):
            dt.set(cpu, name, struct.pack("<Q", t.timer_hz))
    # One window over the peripherals and the log pages above DRAM.
    dt.set(io, "ranges", struct.pack("<QQQ", 0, t.io_base, LOG_PA + 0x20000 - t.io_base))
    dt.set(io + "/uart0", "reg", struct.pack("<QQ", LOG_PA - t.io_base, LOG_SIZE))
    dt.set(io + "/pl031-rtc", "reg", struct.pack("<QQ", RTC_PA - t.io_base, 0x1000))
    gicd, gicd_size, gicr, gicr_size = t.gic
    gicr_size = gicr_size or cores * 0x20000
    dt.set(io + "/gic", "compatible", b"gic,vmapple1\0ARM,gicv3\0")
    dt.set(io + "/gic", "reg", struct.pack("<QQQQQQ", gicd - t.io_base, gicd_size, gicr - t.io_base, gicr_size,
                                           gicd - t.io_base, 0x1000))
    if t.msdc1:  # its presence turns on drivers/experimental/mt6893/mt6893_msdc.cpp, which polls and needs no interrupt
        path = io + "/mt6893-msdc1"
        dt.nodes[path], dt.children[path] = {}, []
        dt.children[io].append(path)
        dt.set(path, "name", b"mt6893-msdc1\0")
        dt.set(path, "compatible", b"malum,mt6893-msdc\0")
        regs, regs_size, top, top_size = t.msdc1
        dt.set(path, "reg", struct.pack("<QQQQ", regs - t.io_base, regs_size, top - t.io_base, top_size))
    if display:  # malum_display=1: turns on drivers/experimental/mt6893/mt6893_iomfb.cpp. IOMobileFramebuffer.framework counts nodes of this device_type
        path, (regs, interrupt) = io + "/disp0", t.display
        dt.nodes[path], dt.children[path] = {}, []
        dt.children[io].append(path)
        dt.set(path, "name", b"disp0\0")
        dt.set(path, "device_type", b"display-subsystem\0")
        dt.set(path, "compatible", b"malum,mt6893-display\0")
        dt.set(path, "malum-memory", struct.pack("<5Q", regs, DISP_SIZE, FBS_PA, FBS_SIZE, LOG_PA))
        if interrupt is None:
            dt.set(path, "malum-simulated", bytes(4))
        else:
            dt.set(path, "interrupt-parent", dt.get(io + "/gic", "AAPL,phandle"))
            dt.set(path, "interrupts", struct.pack("<II", interrupt, 1))  # level, active high
    if t.ufs:  # drivers/experimental/mt6893/mt6893_ufs.cpp, which needs malum_ufs=1 as well
        path = io + "/mt6893-ufs"
        dt.nodes[path], dt.children[path] = {}, []
        dt.children[io].append(path)
        regs, regs_size, interrupt = t.ufs
        dt.set(path, "name", b"mt6893-ufs\0")
        dt.set(path, "compatible", b"malum,mt6893-ufs\0")
        dt.set(path, "reg", struct.pack("<QQ", regs - t.io_base, regs_size))
        dt.set(path, "malum-regs", struct.pack("<QQ", regs, regs_size))
        dt.set(path, "interrupt-parent", dt.get(io + "/gic", "AAPL,phandle"))
        dt.set(path, "interrupts", struct.pack("<II", interrupt, 1))
        if any(d.startswith("-DUFS_PCI_CONFIG") for d in t.defines):
            dt.set(path, "malum-generic", struct.pack("<I", 1))
    if t.connsys:  # says only that it exists: drivers/experimental/mt6635/mt6893_connsys_regs.hpp has the addresses
        path = io + "/mt6893-connsys"
        dt.nodes[path], dt.children[path] = {}, []
        dt.children[io].append(path)
        dt.set(path, "name", b"mt6893-connsys\0")
        dt.set(path, "compatible", b"malum,mt6893-connsys\0")
        if radio_size:
            dt.set(path, "radio-files", struct.pack("<QQ", RADIO_PA, radio_size))
    # For boards/experimental/retroid-pocket-4-pro/kext/mt6893_pad.cpp, mt6893_touch.cpp and mt6893_buttons.cpp, if their boot-args turn them on.
    for name, regs, interrupt in ([t.pad] if t.pad else []) + [(*polled, None) for polled in t.polled]:
        path = f"{io}/{name}"
        dt.nodes[path], dt.children[path] = {}, []
        dt.children[io].append(path)
        dt.set(path, "name", name.encode() + b"\0")
        dt.set(path, "compatible", f"malum,{name}".encode() + b"\0")
        dt.set(path, "reg", struct.pack("<QQ", regs - t.io_base, 0x1000))
        if interrupt is not None:
            dt.set(path, "interrupt-parent", dt.get(io + "/gic", "AAPL,phandle"))
            dt.set(path, "interrupts", struct.pack("<II", interrupt, 1))  # level, active high
    if gpu:  # its presence lets drivers/experimental/mt6893/mt6893_gpu.cpp do what the boot argument malum_gpu asks for
        path, (regs, regs_size, interrupts) = io + "/mt6893-gpu", t.gpu
        dt.nodes[path], dt.children[path] = {}, []
        dt.children[io].append(path)
        dt.set(path, "name", b"mt6893-gpu\0")
        dt.set(path, "compatible", b"malum,mt6893-gpu\0")
        if interrupts:
            dt.set(path, "reg", struct.pack("<QQ", regs - t.io_base, regs_size))
            dt.set(path, "interrupt-parent", dt.get(io + "/gic", "AAPL,phandle"))
            dt.set(path, "interrupts", b"".join(struct.pack("<II", i, 1) for i in interrupts))  # level, active high
        else:
            dt.set(path, "malum-simulated", struct.pack("<Q", regs))
    if t.safety:  # turns on drivers/experimental/mt6893/mt6893_safety.cpp. QEMU has none of its hardware: there the readings are made up
        path = io + ("/mt6893-safety" if t.msdc1 else "/mt6893-safety-sim")
        dt.nodes[path], dt.children[path] = {}, []
        dt.children[io].append(path)
        dt.set(path, "name", path.rsplit("/", 1)[1].encode() + b"\0")
        dt.set(path, "compatible", b"malum,mt6893-safety\0")
    # malum_heat_warning=1, drivers/experimental/mt6893/mt6893_heat.cpp. As on a Mac: starts Apple's driver that reads this key. The node is
    # that of Pectin's a51b16f4 by Cosmo (MIT, licenses/pectin.txt).
    if heat:
        path = io + "/smc-tempsensor"
        dt.nodes[path], dt.children[path] = {}, []
        dt.children[io].append(path)
        dt.set(path, "name", b"smc-tempsensor\0")
        dt.set(path, "device_type", b"smctempsensor\0")
        dt.set(path, "compatible", b"smc-tempsensor\0")
        dt.set(path, "sensor", b"mTPL")
        dt.set(path, "timerInterval", struct.pack("<I", 1000))  # ms
    if tuning:  # for drivers/experimental/mt6893/mt6893_audio_hw.cpp, if malum_audio=1 turns it on
        path = f"{io}/mt6893-audio"
        dt.nodes[path], dt.children[path] = {}, []
        dt.children[io].append(path)
        dt.set(path, "name", b"mt6893-audio\0")
        dt.set(path, "compatible", b"malum,mt6893-audio\0")
        dt.set(path, "speaker-tuning", tuning)
    if t.xhci and usb_frame_va:
        # The bridge that drivers/experimental/mt6893/mt6893_usb.cpp emulates: a page of the kext as configuration space and MSI frame,
        # and a window of one BAR (apple_usb_bridge.hpp) over the controller.
        frame = struct.pack("<QQ", KC_PA + usb_frame_va - KC_VIRT - t.io_base, 0x1000)
        dt.set(io + "/pcie", "reg", frame)
        dt.set(io + "/pcie", "ranges", struct.pack("<IQQQ", 0x02000000, 0x40000000, t.xhci - t.io_base, 0x100000))
        dt.set(io + "/pcie", "msi-frame-index", struct.pack("<I", 2))
        dt.set(io + "/gic", "reg", struct.pack("<QQQQ", gicd - t.io_base, gicd_size, gicr - t.io_base, gicr_size) + frame)
    elif t.pcie:
        ecam, ecam_size, window, window_size, frame, first_irq = t.pcie
        dt.set(io + "/pcie", "reg", struct.pack("<QQ", ecam - t.io_base, ecam_size))
        dt.set(io + "/pcie", "ranges", struct.pack("<IQQQ", 0x02000000, window, window - t.io_base, window_size))
        dt.set(io + "/pcie", "bus-range", struct.pack("<II", 0, 0))
        dt.set(io + "/pcie", "interrupt-base", struct.pack("<I", first_irq))
        dt.set(io + "/gic", "reg", struct.pack("<QQQQQQ", gicd - t.io_base, gicd_size, gicr - t.io_base, gicr_size,
                                               frame - t.io_base, 0x1000))  # msi-frame-index 2
    else:
        drop(io + "/pcie")
    for name in ("aes", "avp-ctrr", "avp-rtc", "avp-sealed-registers", "gfx", "pl061-buttons", "pvpanic",
                 "iosurface-mapper"):
        drop(f"{io}/{name}")
    drop("/device-tree/port-virtual-1")
    drop("/device-tree/product/util")  # Virtualization's VirtIO storage, at a fixed 0x30010000
    return dt.serialize()


def place_picture(rd_size: int) -> tuple[int, int]:
    """Where the picture goes, and the end of the memory that the kernel keeps out of its free pages. The picture is
    inside it, after the RAM disk, so the kernel maps it, cacheable, and gives it to nobody."""
    picture = (RD_PA + rd_size + 0x3FFF) & ~0x3FFF
    top = (picture + PICTURE_SIZE + 0x3FFFFF) & ~0x3FFFFF
    # Behind it the kernel puts its page tables, the lists of its pages and 48 bytes for each page, before ram_release() can look.
    room = min([first for first, _ in HOLES if first > PHYS_BASE] + [PHYS_BASE + MEM_SIZE - PANIC_SIZE])
    if top + 0x4000000 > min(room, PHYS_BASE + EARLY_MAP) or picture < PANEL_PA + PANEL_SIZE and PANEL_PA < top:
        raise SystemExit("no room for the RAM disk and the screen")
    return picture, top


def boot_args(dt_size: int, top: int, extra: str) -> bytes:
    ba = bytearray(0x1000)
    struct.pack_into("<HHIQQQQ", ba, 0, 2, 2, 0, VIRT_BASE, PHYS_BASE, MEM_SIZE - PANIC_SIZE, top)
    struct.pack_into("<QI", ba, 0x60, VIRT_BASE + DT_PA - PHYS_BASE, dt_size)
    line = f"debug=0x14e serial=3 -v -noprogressonce keepsyms=1 -vm_compressor_wk_sw cpus=1 {extra}".encode()
    if len(line) > 1023:
        raise ValueError("boot-args too long")
    ba[0x6C:0x6C + len(line)] = line
    struct.pack_into("<Q", ba, 0x478, DRAM[1])  # the kernel compares it with dram-size
    struct.pack_into("<Q", ba, RAM["BA_EARLY_MAP"], EARLY_MAP)
    return bytes(ba)


def build_loader(t: Target, image_size: int, trace: bool, connsys: bool = False, fan_max: int = 100,
                 backlight: int | None = None, from_bootloader: bool = False) -> bytes:
    prefix = os.environ.get("CROSS_COMPILE", "aarch64-linux-gnu-")
    script = ("ENTRY(_start) SECTIONS { . = 0; .all : { *(.text.head) *(.text*) *(.rodata*) *(.data*) *(.got*) *(.bss*) } "
              ". = ALIGN(64); payload = .; /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) } }")
    with tempfile.TemporaryDirectory() as td:
        lds, elf, raw = Path(td) / "l.ld", Path(td) / "l.elf", Path(td) / "l.bin"
        lds.write_text(script)
        subprocess.run([prefix + "gcc", "-Os", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-nostdlib", "-static",
                        "-fpie", "-mcpu=cortex-a55", "-mgeneral-regs-only", "-mstrict-align", "-fno-stack-protector",
                        "-fno-builtin", "-fno-tree-loop-distribute-patterns", "-ffixed-x18", *t.defines,
                        *(["-DCONNSYS_STATE"] if connsys else []),
                        *([f"-DBACKLIGHT={backlight}u"] if backlight is not None else []),
                        *(["-DFROM_BOOTLOADER"] if from_bootloader else []), f"-DFAN_MAX_DUTY={255 * fan_max // 100}u",
                        *([*t.monitor, f"-DTRACE_PA={KC_PA + TRACE_VA - KC_VIRT:#x}UL", f"-DTRACE_SIZE={TRACE_SIZE:#x}UL"]
                          if trace else []),
                        f"-DLOG_PA={LOG_PA:#x}UL", f"-DLOG_SIZE={LOG_SIZE:#x}UL",
                        f"-DRTC_PA={RTC_PA:#x}UL", f"-DRTC_SIZE={RTC_SIZE:#x}UL", f"-DIMAGE_SIZE={image_size:#x}",
                        f"-DPANEL_PA={PANEL_PA:#x}UL",
                        "-Wl,--build-id=none,-no-pie,--no-warn-rwx-segments", f"-Wl,-T,{lds}",
                        *[str(HERE / name) for name in ("loader.S", "loader.c", "cores.c", "../kext/rotate.c")],
                        "-o", str(elf)], check=True)
        subprocess.run([prefix + "objcopy", "-O", "binary", str(elf), str(raw)], check=True)
        blob = raw.read_bytes()
        return blob + bytes(-len(blob) % 64)


NIGHT_FAN_MAX = 40


def safety_choice(choice: str | None, device: bool, fan_max: int | None, extra_args: str) -> tuple[str, int]:
    """The boot arguments with the safety layer's, and the fan's limit. Without a choice every image of the device has the
    protection, and QEMU, which has nothing to protect, does not. malum_safety= in --extra-args counts, too."""
    if any(arg.startswith("malum_safety=") for arg in extra_args.split()):
        if choice:
            raise ValueError("give either --safety or malum_safety= in --extra-args")
        return extra_args, fan_max or 100
    choice = choice or ("on" if device else "none")
    if choice == "none":
        if fan_max or any(arg.startswith("malum_safety_") for arg in extra_args.split()):
            raise ValueError("--fan-max and malum_safety_... do nothing without the safety layer (--safety)")
        return extra_args, 100
    if choice == "night":
        if (fan_max or NIGHT_FAN_MAX) > NIGHT_FAN_MAX:
            raise ValueError(f"--safety night takes a --fan-max of {NIGHT_FAN_MAX} at most")
        fan_max = fan_max or NIGHT_FAN_MAX
    return f"{extra_args} malum_safety={2 if choice == 'night' else 1}".strip(), fan_max or 100


def safety_warning(cpus: int, run_limit: int, extra_args: str) -> str | None:
    """For an image of the device: a long or multi-core run heats it, and Linux has switched the fan off."""
    if any(arg in ("malum_safety=1", "malum_safety=2") for arg in extra_args.split()):
        return None
    why = [f"{cpus.bit_count()} cores"] * (cpus.bit_count() > 1) + [f"a run limit of {run_limit} s"] * (run_limit > 300)
    if not why:
        return None
    return (f"[PACK] WARNING: NO PROTECTION with {' and '.join(why)}: nothing watches temperature and battery, and the fan stays "
            "off. Leave out --safety none (or malum_safety=0)")


UFS_BUILDS = {"read-only": b"[UFS] read-only build", "link-start": b"[UFS] link-start build, no data writes",
              "userdata": b"[UFS] userdata build, writes only there", "writes": b"[UFS] build with writes"}


def check_ufs_build(kc: bytes, wanted: str = "read-only") -> None:
    """The internal storage holds the firmware: what a kernel's UFS driver can do there has to be what was asked for, and one
    that writes anywhere is for QEMU only."""
    if UFS_BUILDS["writes"] in kc:
        raise SystemExit("this kernel's UFS driver can write (build_mt6893_kext.py --ufs-writes): for QEMU only")
    found = [name for name, text in UFS_BUILDS.items() if text in kc]
    if found != [wanted]:
        raise SystemExit(f"this kernel's UFS driver is the {' and '.join(found) or 'unknown'} build, not the {wanted} one "
                         "(--ufs-link-start or --ufs-userdata, here and for build_mt6893_kext.py)")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--kernel", type=Path, required=True)
    ap.add_argument("--trustcache", type=Path, required=True, nargs="+",
                    help="more than one, or --extra-bins, are merged: the kernel ignores all but the first two modules")
    ap.add_argument("--extra-bins", type=Path, nargs="+", default=[], metavar="MACHO", help="programs of ours to trust")
    ap.add_argument("--ramdisk", type=Path, help="raw APFS image, used as rd=md0")
    ap.add_argument("--root", choices=("system",), help="start from the disk's volume with the System role")
    ap.add_argument("--target", choices=TARGETS, default="mt6893")
    ap.add_argument("--trace", action="store_true", help="for an el1_only.py --trace kernel")
    ap.add_argument("--run-limit", type=int, default=300, metavar="SECONDS",
                    help="reset the device this long after the loader started, healthy or not (default 300, 31 or more)")
    ap.add_argument("--test", default="none", metavar="hang:SECONDS|panic:SECONDS|panic-console:SECONDS",
                    help="break the kernel on purpose after this time, to test the watchdog, or the console after a panic "
                    "that interrupts it")
    ap.add_argument("--screen", choices=SCREENS, default="console",
                    help="what to show if Linux left its display running: the console in landscape (default), the same in "
                    "portrait, drawn straight to the panel, or a test pattern")
    ap.add_argument("--usb", type=Path, metavar="JSON",
                    help="usb.json of build_mt6893_kext.py: let macOS drive the USB port (not for QEMU)")
    ap.add_argument("--ufs-userdata", action="store_true",
                    help="take a kernel of build_mt6893_kext.py --ufs-userdata, whose UFS driver can WRITE to the userdata "
                    "partition. It does so only with malum_ufs_write=GUID in --extra-args")
    ap.add_argument("--ufs-link-start", action="store_true",
                    help="mt6893: the kernel's UFS driver may start the link, which needs malum_ufs_cold=1 as well")
    ap.add_argument("--ufs-running", action="store_true", help="qemu-ufs: the loader brings up the link, as Linux would")
    ap.add_argument("--pad-test", action="store_true",
                    help="QEMU: feed gamepad, touchscreen and volume keys through the PL011 (tests/mt6893_pad_feed.py)")
    ap.add_argument("--timer-hz", type=int, metavar="HZ",
                    help="QEMU: the timer that macOS is told. 13000000 together with -cpu cortex-a55,cntfrq=13000000 is the "
                         "device's, and shows what assumes Apple's 24 MHz. It has to be what QEMU has (62500000)")
    ap.add_argument("--cores", type=int, choices=range(1, MAX_CORES + 1), metavar="N",
                    help="cores to describe: 8 on the device, all that exist in QEMU (-smp, default 2 there). "
                         "How many of them start is up to --cpus")
    ap.add_argument("--cpus", type=lambda v: int(v, 16), default=1, metavar="MASK",
                    help="cores that macOS uses, hexadecimal: f is the four Cortex-A55. Linux can choose others with "
                         "macos.cpus=MASK on the kexec command line")
    ap.add_argument("--mhz", default="0", metavar="A55[,A78[,PRIME]]",
                    help="highest clock per cluster, rounded down to one that Linux uses; 0 leaves it alone (default). "
                         "Also macos.mhz= on the kexec command line")
    ap.add_argument("--connsys-state", action="store_true",
                    help="test images: print whether Linux left the Wi-Fi and Bluetooth subsystem powered (reads only)")
    ap.add_argument("--gpu", type=int, choices=range(1, 8), metavar="STEP",
                    help="bring the GPU up as far as this step, 1 (print its state) to 6 (page fault) or 7 (draw the desktop); "
                         "drivers/experimental/mt6893/mt6893_gpu.cpp")
    ap.add_argument("--radio-files", type=Path, metavar="DIR",
                    help="the device's own Wi-Fi and Bluetooth firmware and calibration files. The image then holds them: "
                         "do not pass it on")
    ap.add_argument("--safety", choices=("on", "night", "none"),
                    help="on (default for the device): the fan follows the temperature, and heat or an empty battery switch the "
                    "power off, so that somebody must press the button. night: for runs that nobody watches, the fan at "
                    f"{NIGHT_FAN_MAX} %% at most, and it only reports what would switch off. none: no fan and no protection, for "
                    "short runs on one core (default for QEMU)")
    ap.add_argument("--fan-max", type=int, choices=range(30, 101), metavar="PERCENT",
                    help="short test images only: the fan never runs faster, not even when it is hot or a sensor fails")
    ap.add_argument("--speaker-tuning", type=Path, metavar="FILE",
                    help="private settings of the speaker amplifiers; without them malum_audio=1 does nothing")
    ap.add_argument("--backlight", type=int, choices=range(256), metavar="LEVEL",
                    help="0 to 255; default: as Linux or the bootloader left it")
    ap.add_argument("--from-bootloader", action="store_true",
                    help="for a start without Linux before it: take the display over as the bootloader leaves it")
    ap.add_argument("--ram", choices=LAYOUTS,
                    help="all: everything that is not the firmware's, about 7.7 GiB, in pieces (default). small: 2.9 GiB in one "
                    "piece, as before, and for a RAM disk that is too large for the first piece")
    ap.add_argument("--extra-args", default="")
    ap.add_argument("--out", type=Path, required=True)
    a = ap.parse_args()
    t = TARGETS[a.target]
    if a.timer_hz is not None:
        if a.target == "mt6893" or not 1_000_000 <= a.timer_hz < 1_000_000_000:
            ap.error("--timer-hz is for the QEMU targets, 1 MHz to 1 GHz")
        t = replace(t, timer_hz=a.timer_hz)
    if a.ufs_running:
        if a.target != "qemu-ufs":
            ap.error("--ufs-running is for --target qemu-ufs")
        t = replace(t, defines=(*t.defines, "-DUFS_RUNNING"))
    if a.pad_test:
        if t.pad:
            ap.error("--pad-test is for the QEMU targets")
        t = replace(t, pad=PAD_TEST, polled=POLLED_TEST)
    try:
        a.extra_args, a.fan_max = safety_choice(a.safety, bool(t.msdc1), a.fan_max, a.extra_args)
    except ValueError as e:
        ap.error(str(e))
    if any(arg.startswith("malum_safety=") for arg in a.extra_args.split()):  # the loader's part of it is the fan
        t = replace(t, safety=True, defines=t.defines + (("-DFAN",) if t.msdc1 else ()))
    if a.speaker_tuning and not (t.msdc1 and t.safety):
        ap.error("--speaker-tuning is for the device, with malum_safety= in --extra-args")
    test, _, test_s = a.test.partition(":")
    if test not in TESTS or (test != "none") != test_s.isdigit():
        ap.error("--test takes hang:SECONDS, panic:SECONDS or panic-console:SECONDS")
    if not 31 <= a.run_limit <= 86400:
        ap.error("--run-limit takes 31 to 86400 seconds")
    if bool(a.ramdisk) == bool(a.root):
        ap.error("give either --ramdisk or --root")
    cores = 1 if a.trace else a.cores or (MAX_CORES if t.mpidr_shift else 2)  # trace.S has one writer
    if a.cpus >> cores or not a.cpus:
        ap.error(f"--cpus {a.cpus:x} names cores beyond the {cores} described" + (" (one with --trace)" if a.trace else ""))
    if a.connsys_state and not t.xhci:
        ap.error("--connsys-state reads registers that only the device has")
    if (a.backlight is not None or a.from_bootloader) and not t.xhci:
        ap.error("--backlight and --from-bootloader are for the device")
    limits = [int(v) for v in a.mhz.split(",")]
    if len(limits) > 3 or not all(0 <= v <= 2600 for v in limits):
        ap.error("--mhz takes up to three clocks of at most 2600 MHz")
    if "malum_cpu=1" in a.extra_args.split() and not all(limits + [0] * (3 - len(limits))):
        ap.error("malum_cpu=1 needs --mhz with a clock for each of the three clusters to start from, 1350,1335,1370")
    if "malum_cpu=1" in a.extra_args.split() and any(0 < int(v) < 95 for v in re.findall(r"\bmalum_safety_c=(\d+)", a.extra_args)):
        ap.error("malum_cpu=1 slows the cores down between 80 and 90 C: malum_safety_c below 95 would power off instead")
    mhz = sum(v << i * 16 for i, v in enumerate(limits))
    if t.msdc1 and (warning := safety_warning(a.cpus, a.run_limit, a.extra_args)):
        print(warning, file=sys.stderr)
    kc, blobs = a.kernel.read_bytes(), [p.read_bytes() for p in a.trustcache]
    try:
        el1_only.check_tlbi(kc)
    except RuntimeError as error:
        raise SystemExit(f"{a.kernel}: {error}. Make it again with el1_only.py") from None
    if len(blobs) > 1 or a.extra_bins:
        tc, count = merge_trustcaches(blobs, extra_bins=a.extra_bins)
        print(f"[PACK] {len(blobs)} trust caches and {len(a.extra_bins)} programs: {count:,} entries, {len(tc):,} bytes")
    else:
        tc = unwrap_trustcache(blobs[0])
    if a.target == "mt6893":
        check_ufs_build(kc, "link-start" if a.ufs_link_start else "userdata" if a.ufs_userdata else "read-only")
    rd = a.ramdisk.read_bytes() if a.ramdisk else b""
    layout_name = a.ram or ("small" if len(rd) > 0x8000000 else "all")
    use_layout(layout_name)
    if len(tc) > KC_PA - PHYS_BASE or KC_PA + parse_macho_vm_span(kc) > DT_PA:
        raise SystemExit("the trust cache or the kernelcache does not fit its place")
    if a.radio_files and not t.connsys:
        ap.error("--radio-files is for the device")
    radio = radio_package(a.radio_files) if a.radio_files else b""
    dt = device_tree((DOWNLOADS / "DeviceTree.vma2macosap.bin").read_bytes(), t, cores, len(tc), len(rd), bool(a.root),
                     check_usb_frame(kc, int(json.loads(a.usb.read_text())["msi_frame_va"], 0)) if a.usb else None,
                     display="malum_display=1" in a.extra_args.split(), gpu=bool(a.gpu),
                     radio_size=len(radio), tuning=speaker_tuning(a.speaker_tuning) if a.speaker_tuning else b"",
                     heat="malum_heat_warning=1" in a.extra_args.split())
    if len(dt) > BA_PA - DT_PA:
        raise SystemExit("the device tree does not fit its place")
    picture, top = place_picture(len(rd))
    # malum_pci: the kext's PCIe bridge for USB steps aside for the machine's own.
    ba = boot_args(len(dt), top, f"{'rd=md0 ' if rd else ''}{'malum_pci=1 ' if t.pcie else ''}"
                   f"{f'malum_gpu={a.gpu} ' if a.gpu else ''}"
                   f"{f'malum_fan_max={a.fan_max} ' if a.fan_max < 100 else ''}{a.extra_args}")
    regs = [dt.index(struct.pack("<I", CORE_REG + i)) + DT_PA for i in range(cores)]
    cores_config = [cores, a.cpus, mhz, int(t.psci_smc), t.mpidr_shift, t.gic[2] if t.mpidr_shift else 0, t.clock_sram,
                    BA_PA + ba.index(b" cpus=1 ") + 6, *regs, *[0] * (MAX_CORES - cores)]
    kc += bytes(parse_macho_vm_span(kc) - len(kc))
    parts = [(PHYS_BASE, tc), (KC_PA, kc), (DT_PA, dt), (BA_PA, ba)] + ([(RD_PA, rd)] if rd else [])
    parts += [(RADIO_PA, radio)] if radio else []
    head = 0x8000
    layout, at = [], head
    for dest, data in parts:
        layout.append((at, dest, len(data)))
        at += (len(data) + 0xFFF) & ~0xFFF
    for _, dest, size in layout:
        if any(dest < after and first < dest + size for first, after in HOLES):
            raise SystemExit(f"{dest:#x} + {size:#x} reaches into the firmware's memory")
    loader = build_loader(t, at, a.trace, a.connsys_state, a.fan_max, a.backlight, a.from_bootloader)
    table = struct.pack("<11Q", LOG_MAGIC, KC_PA + KERNEL_ENTRY - KC_VIRT, BA_PA, len(layout),
                        a.run_limit, TESTS[test], int(test_s or 0), int(time.time()),
                        SCREENS.index(a.screen), picture, VIRT_BASE + picture - PHYS_BASE)
    table += struct.pack("<16Q", *cores_config)
    table += b"".join(struct.pack("<3Q", *p) for p in layout)
    if len(loader) + len(table) > head:
        raise SystemExit("the loader is too large")
    with a.out.open("wb") as f:
        f.write((loader + table).ljust(head, b"\0"))
        for (offset, _, _), (_, data) in zip(layout, parts):
            f.seek(offset)
            f.write(data)
        f.truncate(at)
    print(f"[PACK] {a.target}: {a.out} ({at:,} bytes, loader {len(loader)}), kernel at {KC_PA:#x}, top {top:#x}, "
          f"RAM {layout_name}: {sum(size for _, size in usable_ram()) / (1 << 30):.2f} GiB in {len(usable_ram())} pieces")


if __name__ == "__main__":
    main()

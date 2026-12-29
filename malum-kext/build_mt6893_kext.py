#!/usr/bin/env python3
"""Build and inject the freestanding C++20 MediaTek MT6893 (Retroid Pocket 4 Pro) kext into macOS 27.3.1 vma2.

usage: build_mt6893_kext.py --kc-ref VMA2 --kc-in INJECTED --kc-out OUT, or --compile-only [--synthetic-kpi]

Uses the FairPlayIOKit RO/RX/RW regions of build_malum_kext.py and the same bsd_init hook. The add-on slot and the
first 16 KiB of RW stay free for malum-boot/mt6893/el1_only.py (code, --trace ring), which runs on the output of this
script. It does not scan the kext, so this script refuses HVC, SMC and implementation-defined registers in it.

Also patches Apple's USB stack for the USB controller (docs/APPLE-USB-STACK.md) and writes BUILD_DIR/usb.json, which
malum-boot/mt6893/pack.py --usb takes. Without that option nothing drives the controller.
"""
from __future__ import annotations

import argparse
import bisect
import json
import os
import re
import struct
import subprocess
import sys
from pathlib import Path

import apple_usb_patches
import gen_vma2_kpi
from build_malum_kext import (
    HOOK_BL_VA,
    HOOK_EXPECTED_INSN,
    KEXT_RO_VA,
    KEXT_RW2_MAX,
    KEXT_RW2_VA,
    KEXT_RW_MAX,
    KEXT_RW_VA,
    KEXT_RX_MAX,
    KEXT_RX_VA,
    VIRT_BASE,
    check_kernelcache_room,
    enc_b,
    enc_bl,
    generate_linker_script,
    hook_halt,
    inject_kext_regions,
    validate_region_sizes,
)

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "malum-xlate"))
from usb_single_interrupter import apply_single_interrupter_patches  # noqa: E402
from inject_el1_shim import HALT_STRINGS, TEXT_EXEC_OFF, TEXT_EXEC_SIZE, find_function_by_strings  # noqa: E402

SOURCES = (
    ("osmetaclass_lock.cpp", "-Oz"),
    ("mt6893_entry.cpp", "-Oz"),
    ("radio_journal.cpp", "-Oz"),
    ("nvram_controller.cpp", "-Oz"),
    ("mt6893_nvram.cpp", "-Oz"),
    ("mt6893_i2c.cpp", "-Oz"),
    ("mt6893_pmic.cpp", "-Oz"),
    ("mt6893_safety.cpp", "-Oz"),
    ("mt6893_clock.cpp", "-Oz"),
    ("mt6893_cpu_labels.cpp", "-Oz"),
    ("mt6893_sched_big.cpp", "-Oz"),
    ("mt6893_awake.cpp", "-Oz"),
    ("mt6893_charge.cpp", "-Oz"),
    ("mt6893_shutdown.cpp", "-Oz"),
    ("mt6893_load.cpp", "-O2"),
    ("mt6893_load_log.cpp", "-Oz"),
    ("mt6893_ram.cpp", "-O2"),
    ("mt6893_sd_power.cpp", "-Oz"),
    ("mt6893_msdc.cpp", "-Oz"),
    ("mt6893_clock24.cpp", "-Oz"),
    ("mt6893_ufs.cpp", "-O2"),
    ("mt6893_ufs_journal.cpp", "-Oz"),
    ("mt6893_connsys.cpp", "-Oz"),
    ("mt6893_audio.cpp", "-Oz"),
    ("mt6893_audio_hw.cpp", "-Oz"),
    ("mt6893_audio_test.cpp", "-Oz"),
    ("mt6893_usb.cpp", "-Oz"),
    ("mt6893_usb_dma.cpp", "-O2"),
    ("mt6893_display.cpp", "-O2"),
    ("mt6893_display_check.cpp", "-Oz"),
    ("mt6893_iomfb.cpp", "-Oz"),
    ("mt6893_accel.cpp", "-Oz"),
    ("mt6893_clock_identity.cpp", "-Oz"),
    ("../malum-boot/mt6893/rotate.c", "-O2"),  # also in the kernel's text console
    ("mt6893_hid.cpp", "-Oz"),
    ("mt6893_pad.cpp", "-Oz"),
    ("mt6893_touch.cpp", "-Oz"),
    ("mt6893_buttons.cpp", "-Oz"),
    ("mt6893_guide.cpp", "-Oz"),
    ("mt6893_backlight.cpp", "-Oz"),
    ("mt6893_vmm.cpp", "-Oz"),
    ("g77_jm.cpp", "-O2"),
    ("g77_service.cpp", "-O2"),
    ("mt6893_gpu.cpp", "-Oz"),
    ("mt6893_gpu_client.cpp", "-Oz"),
    ("mt6893_gpu_clock.cpp", "-Oz"),
)
# --sim-wifi: macOS's side of Wi-Fi with a simulated radio.
WIFI_SOURCES = tuple((f"wifi_{name}.cpp", "-Oz") for name in (
    "radio_join", "native_wcl_scan", "native_scan_worker", "native_scan_events", "native_wcl_kernel",
    "native_wcl_join", "native_join_worker", "native_skywalk", "native_skywalk_radio", "native_wpa2", "native_sae",
    "native_sae_join", "native_registry", "native_boot",
))
# --wifi: the same with the device's own radio.
OWN_WIFI_SOURCES = (("mt6893_wifi_radio.cpp", "-O2"),)
SIM_WIFI_SOURCES = tuple((f"wifi_{name}.cpp", "-Oz") for name in ("sim", "sim_ap", "sim_host", "sim_radio", "sim_client"))
SIM_WIFI_SYMBOLS = {
    "kpi_apple80211RouteExternal":
        "__Z23apple80211RouteExternalP23IO80211SkywalkInterfaceP20IO80211APIUserClientmP13apple80211reqbb",
    "kpi_IONetworkStack_registerAllNetworkInterfaces": "__ZN14IONetworkStack28registerAllNetworkInterfacesEv",
    **{f"kpi_sock_{name}": f"_sock_{name}" for name in ("socket", "ioctl", "connect", "send", "receive", "close")},
}
# --sim-bt: macOS's side of Bluetooth with a simulated controller. Its AES comes from the Wi-Fi sources.
SIM_BT_SOURCES = tuple((f"{name}.cpp", "-Oz") for name in (
    "bt_serial_port", "bt_hci_port", "bt_sim", "bt_sim_controller", "bt_sim_devices", "wifi_native_wpa2", "wifi_native_sae",
))
# --bluetooth: the same port over the device's own radio (mt6893_bluetooth_radio.hpp, in mt6893_connsys.cpp).
BT_SOURCES = (("bt_serial_port.cpp", "-Oz"), ("bt_hci_port.cpp", "-Oz"))
# Options that add something: name -> define, sources
PARTS = {
    "wifi": ("-DMALUM_WIFI", WIFI_SOURCES + OWN_WIFI_SOURCES),
    "sim_wifi": ("-DMALUM_WIFI_SIM", WIFI_SOURCES + SIM_WIFI_SOURCES),
    "bluetooth": ("-DMALUM_BLUETOOTH", BT_SOURCES),
    "sim_bt": ("-DMALUM_BT_SIM", SIM_BT_SOURCES),
}
VMM_HOOK = "malum_mt6893_vmm_hook"
ENTRY = "malum_mt6893_before_find_bsd_root"
MSI_FRAME = "malum_apple_usb_msi_frame"
HALT_HOOK = "malum_halt_hook"
HALT_RESTART, HALT_RESTART_HOOK, PACIBSP = "kpi_PEHaltRestartInternal", "malum_mt6893_halt_restart_hook", 0xD503237F
VALIDATE, VALIDATE_HOOK, VALIDATE_CALLS = "kpi_cs_validate_hash", "malum_mt6893_cs_validate_hook", 5
# panic_trap_to_debugger(): what panic() calls first, and all of its variants call. No other way leads there.
PANIC, PANIC_HOOK, PANIC_CALLS = "kpi_panic_trap", "malum_mt6893_panic_hook", 4
# Functions that XNU does not export: name, strings that only they use, first instructions, address with --synthetic-kpi.
# reboot_kernel(howto, message) looks at RB_PANIC | RB_QUICK first. halt_all_cpus(reboot) is what hook_halt() changes.
FOUND_BY_STRINGS = (
    ("kpi_reboot_kernel", (b"syncing disks... \0", b"vfs_unmountall\0"), (0xD503237F, 0xD10203FF), 0xFFFFFE00071F0F00),
    ("kpi_halt_all_cpus", HALT_STRINGS, (0xD503237F,), 0xFFFFFE00071F1000),
    (VALIDATE, (b"CODE SIGNING: cs_validate_page: mobj %p off 0x%llx: no hash to validate !?\n\0",),
     (0xD503237F,), 0xFFFFFE00071F1080),
)
# Not in gen_vma2_kpi.py, since only this target uses them: (kext name, symbol, hook, address with --synthetic-kpi)
CONTEXTS = "EjjPN15StandardUSBXHCI26StandardUSBXHCISlotContextEPNS0_30StandardUSBXHCIEndpointContextE"
WATCH_HOOKS = (
    ("kpi_AppleUSBXHCICommandRing_addEndpoint", "__ZN23AppleUSBXHCICommandRing11addEndpoint" + CONTEXTS,
     "malum_mt6893_usb_add_endpoint_hook", 0xFFFFFE00071F0400),
    ("kpi_AppleUSBXHCICommandRing_updateEndpoint", "__ZN23AppleUSBXHCICommandRing14updateEndpoint" + CONTEXTS,
     "malum_mt6893_usb_update_endpoint_hook", 0xFFFFFE00071F0500),
    ("kpi_IOUSBHostHIDDevice_interruptReadComplete", "__ZN18IOUSBHostHIDDevice21interruptReadCompleteEPvij",
     "malum_mt6893_usb_report_hook", 0xFFFFFE00071F0600),
    ("kpi_IOUSBHostHIDDevice_readInterruptPipeAsyncGated",
     "__ZN18IOUSBHostHIDDevice27readInterruptPipeAsyncGatedEv", "malum_mt6893_usb_read_hook", 0xFFFFFE00071F0700),
    ("kpi_IODMACommand_synchronize", "__ZN12IODMACommand11synchronizeEj", "malum_mt6893_usb_synchronize_hook",
     0xFFFFFE00071F0800),
    ("kpi_AppleUSBHostControllerDMACommand_createCopyBuffer",
     "__ZN32AppleUSBHostControllerDMACommand16createCopyBufferEjy", "malum_mt6893_usb_copy_buffer_hook",
     0xFFFFFE00071F0900),
)
# Called, not hooked.
ROOT_DOMAIN = "__ZN14IOPMrootDomain"
POWER_SOURCE = "__ZN15IOPMPowerSource"
CLOCK_MANAGER = "__ZN22IOTimeSyncClockManager"
EXTRA_KPI = (
    ("kpi_IOBufferMemoryDescriptor_setLength", "__ZN24IOBufferMemoryDescriptor9setLengthEm", 0xFFFFFE00071F0A00),
    ("kpi_IOTimeSyncClockManager_sharedClockManager", CLOCK_MANAGER + "18sharedClockManagerEv", 0xFFFFFE00071F0B00),
    ("kpi_IOTimeSyncClockManager_updateTranslationService", CLOCK_MANAGER + "24updateTranslationServiceEv",
     0xFFFFFE00071F0C00),
    ("kpi_IOService_getPMRootDomain", "__ZN9IOService15getPMRootDomainEv", 0xFFFFFE00071F2800),
    ("kpi_IOPMrootDomain_createPMAssertion", ROOT_DOMAIN + "17createPMAssertionEyjP9IOServicePKc", 0xFFFFFE00071F2880),
    ("kpi_IOPMrootDomain_getPMAssertionLevel", ROOT_DOMAIN + "19getPMAssertionLevelEy", 0xFFFFFE00071F2900),
    *((f"kpi_IOPMPowerSource_{name}", f"{POWER_SOURCE}{len(name)}{name}E{args}", 0xFFFFFE00071F2000 + i * 0x80)
      for i, (name, args) in enumerate((
          ("powerSource", "v"), ("setExternalConnected", "b"), ("setExternalChargeCapable", "b"),
          ("setBatteryInstalled", "b"), ("setIsCharging", "b"), ("setCurrentCapacity", "j"), ("setMaxCapacity", "j"),
          ("setTimeRemaining", "i"), ("setAmperage", "i"), ("setVoltage", "j"), ("updateStatus", "v")))),
)
# (function, instruction that must be in it, what it shows). The kext reads and writes private fields of Apple's
# classes at fixed offsets.
FIELD_USES = (
    ("__ZN12IODMACommand7prepareEyybb", 0xF9403815, "ldr x21, [x0, #112]: IODMACommand::reserved"),
    ("__ZN12IODMACommand7prepareEyybb", 0xF94022A2, "ldr x2, [x21, #64]: fMDSummary.fLength"),
    ("__ZN12IODMACommand7prepareEyybb", 0xB900680A, "str w10, [x0, #104]: fActive"),
    ("__ZN12IODMACommand7prepareEyybb", 0xF94026E0, "ldr x0, [x23, #72]: fMemory"),
    ("__ZN12IODMACommand7prepareEyybb", 0xA9060AA1, "stp x1, x2, [x21, #96]: fPreparedOffset, fPreparedLength"),
    ("__ZN12IODMACommand7prepareEyybb", 0x3941DAA9, "ldrb w9, [x21, #118]: fIterateOnly"),
    ("__ZN12IODMACommand7prepareEyybb", 0x3941D6A9, "ldrb w9, [x21, #117]: fCheckAddressing"),
    ("__ZN12IODMACommand7prepareEyybb", 0xF9405AA0, "ldr x0, [x21, #176]: fCopyMD"),
    ("__ZN12IODMACommand11synchronizeEj", 0x3901F695, "strb w21, [x20, #125]: fForceDoubleBuffer"),
    ("__ZN18IOUSBHostHIDDevice27readInterruptPipeAsyncGatedEv", 0xF9407C08, "ldr x8, [x0, #248]: the interrupt pipe"),
    ("__ZN18IOUSBHostHIDDevice27readInterruptPipeAsyncGatedEv", 0xF9408668, "ldr x8, [x19, #264]: the input buffer"),
    ("__ZN18IOUSBHostHIDDevice21interruptReadCompleteEPvij", 0xF9408660, "ldr x0, [x19, #264]: the input buffer"),
    # mt6893_clock_identity.cpp
    (CLOCK_MANAGER + "23findTimeSyncTimeClockIDEv", 0xF9005268, "str x8, [x19, #160]: the clock's identity"),
    (CLOCK_MANAGER + "23findTimeSyncTimeClockIDEv", 0xB940AA62, "ldr w2, [x19, #168]: the audio clock domain"),
    (CLOCK_MANAGER + "23findTimeSyncTimeClockIDEv", 0xB2480108, "orr x8, x8, #0x100000000000000: base of dynamic ones"),
    (CLOCK_MANAGER + "23findTimeSyncTimeClockIDEv", 0xF9005A68, "str x8, [x19, #176]: the same"),
    (CLOCK_MANAGER + "23findTimeSyncTimeClockIDEv", 0x7901727F, "strh wzr, [x19, #184]: the next dynamic one"),
    (CLOCK_MANAGER + "23findTimeSyncTimeClockIDEv", 0x3902EE68, "strb w8, [x19, #187]: there is an identity"),
    (CLOCK_MANAGER + "24updateTranslationServiceEv", 0xF9407C00, "ldr x0, [x0, #248]: the lock"),
    (CLOCK_MANAGER + "5startEP9IOService", 0xF940A268, "ldr x8, [x19, #320]: the translation service"),
)
# Apple's functions that apple_usb_patches.py replaces and that a machine with PCIe of its own still needs.
PCI = "__ZN24AppleVirtualPlatformPCIE"
HOOKED_BODIES = {
    **{f"kpi_AppleVirtualPlatformPCIE_config{op}{bits}_body": f"{PCI}{len(f'config{op}{bits}')}config{op}{bits}E17IOPCIAddressSpace{args}"
       for op, bits, args in (("Read", 32, "h"), ("Read", 16, "h"), ("Read", 8, "h"),
                              ("Write", 32, "hj"), ("Write", 16, "ht"), ("Write", 8, "hh"))},
    "kpi_AppleVirtualPlatformPCIEInterruptResolver_resolve_body":
        "__ZN41AppleVirtualPlatformPCIEInterruptResolver19resolvePCIInterruptEP9IOServicejjPj",
}
# Where IOSurface::parse_properties stores the cache mode that a program asked for. mt6893_accel.cpp takes its place.
PARSE_SURFACE = "__ZN9IOSurface16parse_propertiesEP12OSDictionary"
CACHE_MODE_HOOK = "mt6893_iosurface_cache_mode"
CACHE_MODE_STORE = (0x12180D08,  # and w8, w8, #0xf00
                    0x7128011F,  # cmp w8, #0xa00
                    0x1A9F3109,  # csel w9, w8, wzr, lo
                    0xB9009E69)  # str w9, [x19, #156]
TRACE_RING_BYTES = 0x4000  # el1_only.py TRACE_RING_VA = KEXT_RW_VA, pack.py TRACE_SIZE
# malum_el1_shim.c TRAP_ABI_*, in the first words of the ring: magic, no census function, flags, no FlagM table. The flag
# lets the shim rewrite libcorecrypto's pages like any others, instead of emulating their instructions every time. That
# breaks the self-test in cc_fips_test, which build_mt6893_image.py replaces.
SHIM_POLICY = struct.pack("<4Q", 0x32534E4350415254, 0, 1, 0)
RW_VA, RW_MAX = KEXT_RW_VA + TRACE_RING_BYTES, KEXT_RW_MAX - TRACE_RING_BYTES
# Zero-initialised data in RW2, the rest of the kernel's last data page (build_malum_kext.py), because RW is nearly full.
# What the safety layer, the clocks, a shutdown and the storage need stays in RW.
FAR_BSS_SOURCES = (
    "mt6893_display.cpp", "mt6893_iomfb.cpp", "mt6893_gpu_client.cpp", "mt6893_gpu_clock.cpp", "mt6893_accel.cpp",
    "mt6893_connsys.cpp",
    "wifi_native_registry.cpp", "mt6893_pad.cpp", "mt6893_touch.cpp", "mt6893_hid.cpp", "mt6893_audio.cpp",
)
# Cortex-A55 and Cortex-A78: code for the A55 runs on both.
CXXFLAGS = (
    "--target=aarch64-none-elf", "-mcpu=cortex-a55", "-std=c++20", "-ffreestanding", "-nostdinc++", "-nostdlib",
    "-ffixed-x18", "-fno-unroll-loops", "-ffunction-sections", "-fdata-sections", "-mgeneral-regs-only",
    "-fno-omit-frame-pointer", "-mstrict-align", "-fno-pic", "-fno-pie", "-fno-exceptions", "-fno-rtti",
    "-fno-stack-protector", "-fno-threadsafe-statics", "-fno-use-cxa-atexit", "-fno-builtin", "-Wall", "-Wextra",
    "-Werror",
)
CFLAGS = ("-std=c11", *(f for f in CXXFLAGS if f not in ("-std=c++20", "-nostdinc++", "-fno-rtti",
                                                         "-fno-threadsafe-statics", "-fno-use-cxa-atexit")))


def find_unexported(ref: bytes) -> dict[str, int]:
    found = {}
    for name, strings, start, _ in FOUND_BY_STRINGS:
        va = found[name] = find_function_by_strings(ref, strings)
        if struct.unpack_from(f"<{len(start)}I", ref, va - VIRT_BASE) != start:
            raise RuntimeError(f"unexpected instructions at {name} ({va:#x})")
    return found


# thread_policy_set() checks a real-time thread's request, and nothing exports the limits: ldr w10 (max) and ldr w11 (min),
# each after its adrp, cmp w9, w8 (constraint, computation), ccmp w8, w10, ccmp w8, w11, b.lo to the error.
RT_LIMITS = ("kpi_max_rt_quantum", "kpi_min_rt_quantum")
RT_CHECK = struct.pack("<3I", 0x6B08013F, 0x7A4A2102, 0x7A4B9100)


# proc_pidinfo's thread_info: sched_pri, base_pri and max_priority into pth_curpri, pth_priority and pth_maxpriority.
# mt6893_load_log.cpp reads thread::base_pri.
THREAD_PRIORITIES = struct.pack("<6I", 0x79C3CA88, 0xB90026C8,   # ldrsh w8, [x20, #484]; str w8, [x22, #36]
                                0x79C3CE88, 0xB9002AC8,          # ldrsh w8, [x20, #486]; str w8, [x22, #40]
                                0x79C3D688, 0xB9002EC8)          # ldrsh w8, [x20, #490]; str w8, [x22, #44]


def check_thread_priorities(ref: bytes) -> None:
    if ref.count(THREAD_PRIORITIES) != 1:
        raise RuntimeError("struct thread is not the known one")


def find_rt_limits(ref: bytes) -> dict[str, int]:
    at = ref.find(RT_CHECK)
    if at < 16 or ref.find(RT_CHECK, at + 4) >= 0:
        raise RuntimeError("the kernel's check of real-time threads is not the known one")
    found = {}
    for name, off, reg in zip(RT_LIMITS, (at - 16, at - 8), (10, 11)):
        adrp, ldr = struct.unpack_from("<2I", ref, off)
        if adrp & 0x9F00001F != 0x90000000 | reg or ldr & 0xFFC003FF != 0xB9400000 | reg << 5 | reg:
            raise RuntimeError(f"unexpected load of {name}")
        pages = (adrp >> 5 & 0x7FFFF) << 2 | adrp >> 29 & 3
        pages -= (pages & 1 << 20) << 1
        found[name] = (VIRT_BASE + off & ~0xFFF) + (pages << 12) + ((ldr >> 10 & 0xFFF) << 2)
    return found


def find_halt_restart(ref: bytes, symbols: dict[str, int]) -> int:
    """PEHaltRestartInternal(type, details): PEHaltRestart(type) is nothing but a jump to it."""
    va = symbols["_PEHaltRestart"]
    mov, jump = struct.unpack_from("<2I", ref, va - VIRT_BASE)
    if mov != 0x52800001 or jump >> 26 != 0b000101:  # mov w1, #0; b
        raise RuntimeError("PEHaltRestart is not the known one")
    words = jump & 0x3FFFFFF
    target = va + 4 + 4 * (words - (words >> 25 << 26))
    if struct.unpack_from("<I", ref, target - VIRT_BASE)[0] != PACIBSP:
        raise RuntimeError(f"unexpected instruction at PEHaltRestartInternal ({target:#x})")
    return target


def build(out: Path, kc_ref: Path | None, *, parts: tuple[str, ...] = (),
          defines: tuple[str, ...] = ()) -> tuple[bytes, bytes, bytes, dict[str, int]]:
    """Compile and link; without kc_ref against synthetic KPI addresses. Returns RO, RX, RW and the symbols."""
    here = Path(__file__).resolve().parent
    out.mkdir(parents=True, exist_ok=True)
    kpi = ["--kc", str(kc_ref)] if kc_ref else ["--synthetic"]
    subprocess.run([sys.executable, str(here / "gen_vma2_kpi.py"), "--out-dir", str(out), *kpi], check=True)
    objs = []
    flags = (*CXXFLAGS, *(PARTS[part][0] for part in parts))
    for name, opt in dict.fromkeys(SOURCES + tuple(source for part in parts for source in PARTS[part][1])):
        obj = out / f"{Path(name).stem}.o"
        base = (*flags, *defines) if name.endswith(".cpp") else CFLAGS
        subprocess.run(["clang", *base, opt, f"-I{here}", f"-I{out}", "-c", str(here / name), "-o", str(obj)],
                       check=True)
        objs.append(str(obj))
    script = out / "mt6893_kext.ld"
    text = generate_linker_script(out / "vma2_kpi_addrs.ld", rw_va=RW_VA, far_sources=(),
                                  far_bss_sources=FAR_BSS_SOURCES)
    ref_symbols = gen_vma2_kpi.load_symbols(kc_ref)[0] if kc_ref else {}
    text += "".join(f"PROVIDE({name} = {ref_symbols[symbol] if kc_ref else synthetic:#x});\n"
                    for name, symbol, synthetic in [(n, s, a) for n, s, _, a in WATCH_HOOKS] + [*EXTRA_KPI])
    text += "".join(f"PROVIDE({name} = {ref_symbols[symbol] + 4 if kc_ref else 0xFFFFFE00071F1000 + 0x100 * i:#x});\n"
                    for i, (name, symbol) in enumerate(HOOKED_BODIES.items()))
    if kc_ref:
        ref = kc_ref.read_bytes()
        check_thread_priorities(ref)
        unexported = find_unexported(ref) | find_rt_limits(ref) | {HALT_RESTART: find_halt_restart(ref, ref_symbols)}
        unexported["kpi_IOSurface_cache_mode_stored"] = find_cache_mode_store(ref, ref_symbols) + 4
        unexported[PANIC] = find_panic_trap(ref, ref_symbols["_panic"])
    else:
        unexported = {f[0]: f[3] for f in FOUND_BY_STRINGS} | {n: 0xFFFFFE00071F3000 + 4 * i for i, n in enumerate(RT_LIMITS)}
        unexported["kpi_IOSurface_cache_mode_stored"] = 0xFFFFFE00071F4000
        unexported[HALT_RESTART] = 0xFFFFFE00071F3F00
        unexported[PANIC] = 0xFFFFFE00071F1100
    text += "".join(f"PROVIDE({name} = {va:#x});\n" for name, va in unexported.items())
    if "wifi" in parts or "sim_wifi" in parts:
        text += "".join(f"PROVIDE({name} = {ref_symbols[symbol] if kc_ref else 0xFFFFFE00071F2000 + 0x100 * i:#x});\n"
                        for i, (name, symbol) in enumerate(SIM_WIFI_SYMBOLS.items()))
    script.write_text(text.replace("ENTRY(malum_pi5_before_find_bsd_root)", f"ENTRY({ENTRY})"))
    elf = out / "mt6893_kext.elf"
    roots = (ENTRY, MSI_FRAME, HALT_HOOK, VALIDATE_HOOK, HALT_RESTART_HOOK, CACHE_MODE_HOOK, PANIC_HOOK,
             VMM_HOOK)
    # --icf=safe: functions with the same code are there once, but not those whose address somebody takes. For the space.
    subprocess.run(["ld.lld", "-T", str(script), "--gc-sections", "--icf=safe", "-z", "max-page-size=16384", *[f"--undefined={root}" for root in roots],
                    *objs, "-o", str(elf)], check=True)

    def section(name: str) -> bytes:
        raw = out / f"mt6893_kext{name}.bin"
        subprocess.run(["llvm-objcopy", "-O", "binary", "-j", name, str(elf), str(raw)], check=True)
        data = raw.read_bytes()
        raw.unlink()
        return data

    ro, rx, rw = section(".rodata"), section(".text"), section(".data")
    nm = subprocess.run(["llvm-nm", str(elf)], check=True, capture_output=True, text=True).stdout
    syms = {p[2]: int(p[0], 16) for p in map(str.split, nm.splitlines()) if len(p) == 3}
    if not kc_ref:
        elf.unlink()  # nothing with made-up addresses is left to deploy
    return ro, rx, rw, syms


def check_instructions(rx: bytes, firmware_calls: bool = False) -> None:
    """Fail on what the vendor hypervisor or the firmware would answer, and on registers that only Apple's CPUs have.
    `firmware_calls`: SMC #0 is wanted, for the cold start of the UFS host (mt6893_ufs_power.hpp)."""
    for i, (insn,) in enumerate(struct.iter_unpack("<I", rx[:len(rx) & ~3])):
        call = insn & 0xFFE0001F in (0xD4000002, 0xD4000003)  # HVC, SMC
        call = call and not (firmware_calls and insn == 0xD4000003)
        impl_defined = insn & 0xFFD00000 == 0xD5100000 and insn >> 12 & 15 in (11, 15)
        if call or impl_defined:
            raise RuntimeError(f"instruction {insn:#010x} at {KEXT_RX_VA + i * 4:#x} cannot run on the MT6893")


def patch_usb(kc: bytearray, ref: bytes, ref_symbols: dict[str, int], syms: dict[str, int]) -> int:
    """Hand the controller to AppleUSBXHCIPCI. It has two interrupters and Apple's driver wants three, so send all
    events to the first one."""
    check_fields(ref, ref_symbols)
    set_spec = gen_vma2_kpi.find_iodmacommand_set_specification(ref, ref_symbols)
    log = apple_usb_patches.apply(kc, ref, ref_symbols, set_spec, syms, KEXT_RX_VA, KEXT_RX_VA + KEXT_RX_MAX)
    for _, symbol, hook, _ in WATCH_HOOKS:
        site = ref_symbols[symbol]
        if apple_usb_patches.u32(kc, site) not in (apple_usb_patches.BTI_C, apple_usb_patches.PACIBSP):
            raise RuntimeError(f"unexpected instruction at {symbol} ({site:#x})")
        struct.pack_into("<I", kc, site - VIRT_BASE, enc_b(site, syms[hook]))
    return len(log) + len(apply_single_interrupter_patches(kc, ref_symbols)) + len(WATCH_HOOKS)


def check_fields(ref: bytes, ref_symbols: dict[str, int], uses: tuple[tuple[str, int, str], ...] = FIELD_USES) -> None:
    """Refuse a kernel whose classes are laid out differently: each function up to the next symbol must still use the
    field in the known way."""
    starts = sorted(set(ref_symbols.values()))
    for symbol, insn, what in uses:
        at = ref_symbols[symbol]
        end = starts[bisect.bisect_right(starts, at)]
        if struct.pack("<I", insn) not in [ref[i:i + 4] for i in range(at - VIRT_BASE, end - VIRT_BASE, 4)]:
            raise RuntimeError(f"{symbol} has no {what}")


def find_cache_mode_store(ref: bytes, ref_symbols: dict[str, int]) -> int:
    at = ref_symbols[PARSE_SURFACE] - VIRT_BASE
    end = min(va for va in ref_symbols.values() if va - VIRT_BASE > at) - VIRT_BASE
    pattern = struct.pack("<4I", *CACHE_MODE_STORE)
    if ref.count(pattern, at, end) != 1:
        raise RuntimeError(f"{PARSE_SURFACE} does not store the cache mode in the known way")
    return ref.index(pattern, at, end) + 12 + VIRT_BASE


def patch_cache_mode(kc: bytearray, ref: bytes, ref_symbols: dict[str, int], syms: dict[str, int]) -> int:
    site = find_cache_mode_store(ref, ref_symbols)
    if apple_usb_patches.u32(kc, site) != CACHE_MODE_STORE[-1]:
        raise RuntimeError(f"unexpected instruction at {site:#x}")
    struct.pack_into("<I", kc, site - VIRT_BASE, apple_usb_patches.enc_b(site, syms[CACHE_MODE_HOOK]))
    return site


def start_hid_early(kc: bytearray) -> int:
    """The kernel's own USB HID drivers without their wait for user space. Their matching is deferred until the system
    can say if a user-space driver takes the device; the restore environment never does. Renames the key in their
    personalities, which keeps the size."""
    old, new = b"<key>IOMatchDefer</key>", b"<key>IOMatchDefeR</key>"
    count, at = 0, kc.find(old)
    while at >= 0:
        personality = kc[kc.rindex(b"<dict>", 0, at):kc.index(b"</dict>", at)]
        if re.search(rb"<key>IOClass</key>\s*<string>(IOUSBHostHIDDevice|IOHIDEventDriver)</string>", personality):
            kc[at:at + len(new)] = new
            count += 1
        at = kc.find(old, at + 1)
    if count != 15:
        raise RuntimeError(f"expected 15 deferred HID personalities, found {count}")
    return count


def find_panic_trap(ref: bytes, panic: int) -> int:
    """The first function that panic() calls."""
    for va in range(panic, panic + 0x60, 4):
        insn = struct.unpack_from("<I", ref, va - VIRT_BASE)[0]
        if insn >> 26 == 0b100101:
            target = va + (((insn & 0x3FFFFFF) ^ 0x2000000) - 0x2000000) * 4
            if struct.unpack_from("<I", ref, target - VIRT_BASE)[0] == 0xD503237F:  # pacibsp
                return target
            break
    raise RuntimeError("panic() does not start as expected")


def hook_calls(kc: bytearray, function: int, hook: int, expected: int, what: str) -> None:
    """Lead every call of a kernel function through one of ours."""
    calls = []
    for va in range(VIRT_BASE + TEXT_EXEC_OFF, VIRT_BASE + min(TEXT_EXEC_OFF + TEXT_EXEC_SIZE, len(kc)), 4):
        insn = struct.unpack_from("<I", kc, va - VIRT_BASE)[0]
        if insn >> 26 == 0b100101 and (function - va >> 2) & 0x3FFFFFF == insn & 0x3FFFFFF:
            calls.append(va)
    if len(calls) != expected:
        raise RuntimeError(f"expected {expected} calls of {what}, found {len(calls)}")
    for va in calls:
        struct.pack_into("<I", kc, va - VIRT_BASE, enc_bl(va, hook))


def hook_page_checks(kc: bytearray, function: int, hook: int) -> None:
    """The kernel's check of a signed page goes through mt6893_clock24.cpp."""
    hook_calls(kc, function, hook, VALIDATE_CALLS, "the page check")


def patch_hook(kc: bytearray, entry_va: int) -> None:
    offset = HOOK_BL_VA - VIRT_BASE
    current = struct.unpack_from("<I", kc, offset)[0]
    if current != HOOK_EXPECTED_INSN:
        raise RuntimeError(f"unexpected instruction {current:#010x} at {HOOK_BL_VA:#x}: already holds a kext, or "
                           "another kernel version")
    struct.pack_into("<I", kc, offset, enc_bl(HOOK_BL_VA, entry_va))


def hook_vmm(kc: bytearray, ref: bytes, ref_symbols: dict[str, int], syms: dict[str, int]) -> int:
    """The kernel's handler for kern.hv_vmm_present continues in ours (mt6893_vmm.cpp), which answers 0 to a
    few programs, and to all others what the original does."""
    at = gen_vma2_kpi.find_sysctl_hv_vmm_present(ref, ref_symbols)
    if struct.unpack_from("<I", kc, at - VIRT_BASE)[0] not in (0xD503237F, 0xD503245F):
        raise RuntimeError(f"unexpected instruction at sysctl_hv_vmm_present {at:#x}")
    struct.pack_into("<I", kc, at - VIRT_BASE, enc_b(at, syms[VMM_HOOK]))
    return at


def main(argv: list[str] | None = None) -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--kc-ref", type=Path, default=Path("build/work/vma2_arm64.img"),
                    help="vma2 kernelcache to take the KPI symbols from")
    ap.add_argument("--kc-in", type=Path, help="inject_el1_shim.py output")
    ap.add_argument("--kc-out", type=Path)
    ap.add_argument("--build-dir", type=Path, default=Path("build/mt6893-kext"))
    ap.add_argument("--early-usb-hid", action="store_true",
                    help="USB keyboards and mice without user-space drivers, for the restore environment")
    ap.add_argument("--wifi", action="store_true", help="macOS's Wi-Fi with the device's own radio, for malum_wifi=1")
    ap.add_argument("--sim-wifi", action="store_true",
                    help="add a Wi-Fi interface with a simulated radio, off without the boot argument malum_wifi_sim")
    ap.add_argument("--bluetooth", action="store_true",
                    help="macOS's Bluetooth with the device's own radio, for malum_bluetooth=1")
    ap.add_argument("--sim-bt", action="store_true",
                    help="add Bluetooth with a simulated controller, off without the boot argument malum_bt_sim")
    ufs = ap.add_mutually_exclusive_group()
    ufs.add_argument("--ufs-link-start", action="store_true",
                     help="a UFS driver that can also reset the device and start its link, but still not write data")
    ufs.add_argument("--ufs-userdata", action="store_true",
                     help="a UFS driver that can write, but only to the userdata partition of the device (ufs_userdata.hpp)")
    ufs.add_argument("--ufs-writes", action="store_true",
                    help="a UFS driver that can write, for QEMU only: without it the code to send a write is not there")
    ap.add_argument("--compile-only", action="store_true", help="do not touch a kernelcache")
    ap.add_argument("--synthetic-kpi", action="store_true", help="made-up KPI addresses, needs --compile-only")
    args = ap.parse_args(argv)
    if args.synthetic_kpi and not args.compile_only:
        ap.error("--synthetic-kpi needs --compile-only")
    if not args.compile_only and not (args.kc_in and args.kc_out):
        ap.error("--kc-in and --kc-out are needed without --compile-only")

    parts = tuple(part for part in PARTS if getattr(args, part))
    ro, rx, rw, syms = build(args.build_dir, None if args.synthetic_kpi else args.kc_ref, parts=parts,
                             defines=("-DMALUM_UFS_WRITES",) if args.ufs_writes else
                             ("-DMALUM_UFS_USERDATA",) if args.ufs_userdata else
                             ("-DMALUM_UFS_LINK_START",) if args.ufs_link_start else ())
    check_instructions(rx, args.ufs_writes or args.ufs_userdata or args.ufs_link_start)
    ro_span, rx_span, rw_span = (syms[f"_{n}_end"] - va for n, va in
                                 (("ro", KEXT_RO_VA), ("rx", KEXT_RX_VA), ("rw", RW_VA)))
    rw2_span = syms["_rw2_end"] - KEXT_RW2_VA
    validate_region_sizes(len(ro), ro_span, len(rx), rx_span, rw_span, rw_max=RW_MAX, rw2_span=rw2_span)
    print(f"[MT6893-KEXT] RX {rx_span}, RO {ro_span}, RW {rw_span} of {RW_MAX}, RW2 {rw2_span} of {KEXT_RW2_MAX} bytes, entry {syms[ENTRY]:#x}")
    if args.compile_only:
        return

    kc = bytearray(args.kc_in.read_bytes())
    check_kernelcache_room(kc)
    ref_symbols, _ = gen_vma2_kpi.load_symbols(args.kc_ref)
    if "_IOFindBSDRoot" not in ref_symbols or enc_bl(HOOK_BL_VA, ref_symbols["_IOFindBSDRoot"]) != HOOK_EXPECTED_INSN:
        raise SystemExit(f"ERROR: {args.kc_ref} is not the kernel version that this script is for")
    hook_page_checks(kc, syms[VALIDATE], syms[VALIDATE_HOOK])  # before the kext, which calls the function too
    hook_calls(kc, syms[PANIC], syms[PANIC_HOOK], PANIC_CALLS, "panic_trap_to_debugger")
    inject_kext_regions(kc, ro, rx, rw, rw_span, rw_va=RW_VA, rw_max=RW_MAX, rw2_span=rw2_span)
    ring = KEXT_RW_VA - VIRT_BASE
    kc[ring:ring + TRACE_RING_BYTES] = SHIM_POLICY.ljust(TRACE_RING_BYTES, b"\0")
    patch_hook(kc, syms[ENTRY])
    struct.pack_into("<I", kc, syms[HALT_RESTART] - VIRT_BASE,
                     apple_usb_patches.enc_b(syms[HALT_RESTART], syms[HALT_RESTART_HOOK]))
    halt_va = hook_halt(kc, syms[HALT_HOOK])
    if halt_va != syms["kpi_halt_all_cpus"]:
        raise RuntimeError(f"halt_all_cpus is not the shim's: {halt_va} instead of {syms['kpi_halt_all_cpus']:#x}")
    print(f"[MT6893-KEXT] halt and restart stop the devices first: {halt_va:#x}")
    print(f"[MT6893-KEXT] {patch_usb(kc, args.kc_ref.read_bytes(), ref_symbols, syms)} changes to Apple's USB stack")
    print(f"[MT6893-KEXT] cache mode of IOSurfaces: {patch_cache_mode(kc, args.kc_ref.read_bytes(), ref_symbols, syms):#x}")
    print(f"[MT6893-KEXT] who sees no virtual machine: {hook_vmm(kc, args.kc_ref.read_bytes(), ref_symbols, syms):#x}")
    if args.early_usb_hid:
        print(f"[MT6893-KEXT] {start_hid_early(kc)} HID personalities no longer deferred")
    (args.build_dir / "usb.json").write_text(json.dumps({"msi_frame_va": hex(syms[MSI_FRAME])}) + "\n")
    args.kc_out.parent.mkdir(parents=True, exist_ok=True)
    partial = args.kc_out.with_name(args.kc_out.name + ".tmp")
    partial.write_bytes(kc)
    os.replace(partial, args.kc_out)
    print(f"[MT6893-KEXT] {args.kc_out}")


if __name__ == "__main__":
    main()

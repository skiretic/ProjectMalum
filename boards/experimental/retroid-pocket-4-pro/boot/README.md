# MediaTek MT6893 (Retroid Pocket 4 Pro)

Experimental. The full macOS 27.3.1 (26C91) runs on the device with its desktop, from the internal storage, on all eight cores.
The [kext](../../../../drivers/README.md#mt6893) has the drivers. A run ends at its time limit, and Linux comes back.

The vendor hypervisor keeps EL2, so Linux on the device runs at EL1, and so does macOS. There are two ways to start it:

- from a running Linux with kexec. That flashes nothing.
- without Linux: the bootloader starts a small first stage, and that reads macOS's image from the microSD card. The first stage has to be
  flashed into the boot partition. Linux stays the default. This works on my device.

I have one device. Nothing here has been tried on another one.

| File | What it does |
|---|---|
| `el1_probe.S`, `read_probe.py` | First test: records what EL1 may do, then resets |
| `el1_only.py`, `cave.S` | Replaces the kernel's HVC calls and Apple register accesses, and sends its console to RAM and the screen |
| `loader.S`, `loader.c`, `pack.py` | arm64 Image for kexec: puts the kernel and its boot data in place and starts it |
| `message.c` | Prints the EL1 shim's messages to the RAM console: instructions it does not know, with program, pc and page |
| `rotate.c`, `rotate.h` | Copies rectangles of a landscape picture to the portrait panel. No state, usable anywhere |
| `screen.c`, `screen.h` | Uses it for the kernel's console |
| `cores.c`, `secondary.c`, `cores.h` | Several cores, and their clocks: the loader's part, the kernelcache's part, and the page of records that both write |
| `ram.h`, `ram.c` | Which memory macOS gets: all but the firmware's, 7.73 GiB in twelve pieces; and the kernel's part in that |
| `usb_halt.h` | Part of `loader.c`: stops the USB host controller that Linux leaves running |
| `ramlog.h` | Layout of the RAM console page, with the watchdog's and the display's state |
| `read_log.py` | Prints the RAM console after the watchdog has brought Linux back |
| `crash_report.h`, `crash_report.py` | Why a run ended badly, and its last lines: what the loader keeps for the next macOS, and the same for Linux |
| `thermal_handover.py` | Runs in Linux: prints the argument that passes the temperature sensors' calibration to macOS |
| `fuses.h` | Part of `loader.c`: passes the chip's fuse values on when the first bootloader starts it without Linux |
| `start/store.h`, `start/image_store.py` | The partition that holds kernel images and the choice what to start, and the tool that fills it |
| `start/start.c` | `start_macos`: starts macOS from that partition out of Linux's early start-up, with kexec |
| `start/stage1.c`, `stage1.S`, `bare.cpp`, `card.inc`, `pack_stage1.py` | The first stage: does the same without Linux, started by the bootloader. Has started Linux and macOS on the device |
| `start/read_note.py` | Prints in Linux what the first stage wrote down |
| `start/record.inc` | Its `--record` build: writes down the registers that the bootloader leaves, then starts Linux |
| `trace.S` | `--trace` build: early exceptions, panics and calls, copied out by a second core. Breaks user space |

## Status

| Test | Result |
|---|---|
| QEMU, Cortex-A55, EL1, no EL2 stub, one core, restore RAM disk | Reaches Apple's restore environment in user space |
| QEMU, two to eight cores | The same. Also with a QEMU changed to number its cores as this chip does (MPIDR 0x100 apart), to take PSCI calls by SMC and to mix Cortex-A55 and A78 |
| Device: full macOS | Desktop from the internal storage. The longest run was two hours, started from Linux, with lower CPU clocks and a dark screen |
| Device: cores and clocks | All eight cores, up to 2.0 and 2.6 GHz. |
| Device: start without Linux | Works, several starts on one evening: desktop, Wi-Fi, USB, touch, sound and charging, and an orderly restart into Linux |
| Device: first stage | Linux by default, macOS when it was chosen for one start. Only in QEMU: Vol-Down, a damaged image, a card that doesn't answer |
| Device: `start_macos` | Not tried |
| Device: crash report | After orderly ends it says so. A report after a real panic, hang or freeze hasn't been seen yet |
| Device: probe | Works. 16 KB pages, PSCI through SMC |
| Device: loader | Works. Copies and checks 466 MB, enters the kernel |
| Device: restore environment | Reached in user space, from the RAM disk |
| Device: watchdog | A healthy run lasts until its limit (300 s: reset at 299 s). A hang with interrupts on and a panic, both made on purpose at 40 s, reset 31 s after the last restart |
| Device: clock | macOS starts with the time that Linux passed, some seconds behind. It is not kept over a run |
| Device: screen | The kernel's console text is on the panel, seen by eye and photographed, in portrait. The panel kept getting new frames until the reset |
| Device: landscape | Works, console and desktop. After a panic and a hang it was only checked in QEMU |
| Device: USB | Apple's xHCI driver runs the port, with interrupts. A hub with a keyboard and a mouse works, also after the hub was pulled and put back. USB disks have not been tried |
| `--trace` build | Works on the device. In QEMU it runs until launchd fails, as expected |

What the device needs and QEMU's machine, without EL3 and started cleanly, does not show:

- Interrupt group 0 belongs to the firmware (GICD_CTLR.DS = 0). An access to ICC_BPR0_EL1 from EL1 never returns.
  `el1_only.py` skips the kernel's four group 0 writes in that case.
- Interrupts that Linux left enabled stay enabled over kexec. `loader.c` turns them all off.
- Linux leaves its USB host controller running over kexec, and it goes on writing into memory. `loader.c` halts it before it
  copies the kernel, also when macOS does not use USB.
- AppleVirtualPlatform reads registers at fixed physical addresses. They are reported absent.
- The device tree may only describe the redistributors that exist, 8 of them.
- Some private interrupts are always asserted. Only the timer's is enabled.

## What not to do

Each of these cost time on this device.

- **Don't read all registers of the power chip**, for example through Linux's regmap debugfs. Linux reset within a minute. Read single registers from a list.
- **Don't write to memory that belongs to the firmware**, also not from Linux. The device reset itself about a minute after test marks in three
  reserved areas. Reading them did no harm.
- **Don't touch a block whose clock is off.** The access can hang the bus, and only the watchdog ends that.
- **No atomic instructions while the MMU is off.** They end in a bus error. QEMU doesn't show that.
- **No framebuffer with rows that aren't a multiple of 16 bytes.** The kernel panics early.
- **Don't take `malum_safety=2` for silence.** It only turns the protection into messages. For a run without sound, `malum_audio=0` is needed as well.
- **A script has to stop when a build fails.** One test ran with the old kernel and looked like a result.
- **A test that passes says nothing about what it doesn't measure.** A headphone test and a speaker test passed all of their steps, and both were
  silent. Measure the level in the chip or with the microphone.

## Cores and clocks

The chip has four Cortex-A55 (cores 0 to 3) and four Cortex-A78 (4 to 6, and 7 with a larger cache). macOS starts on
the one that Linux used last, core 0. `pack.py --cpus MASK` names the cores to use, in hexadecimal: `f` is the four A55,
`1f` adds the first A78. `macos.cpus=MASK` on the kexec command line overrides it, so one image serves for all sets. The default is one core.

The kernel starts a core with PSCI CPU_ON. `secondary.c` cleans what the new core reads with its caches off, checks the
core against the mask and calls the firmware with SMC. The core first runs our own code: it notes its ID registers and
how the firmware left it, turns off the private interrupts that Linux had enabled, measures its clock and goes on to
the kernel's entry. A core whose CNTPCT - CNTVCT is not the first core's is stopped there: the kernel compares times of
different cores. `read_log.py` prints the record of each core, how far it got and how many threads it has switched.

The kernel has one scheduler for all cores and does not know that they differ: `cluster-type` in the device tree is
left out, and a thread can land on a slow or a fast core. Putting it in would not help: this kernel makes one cluster of all
cores, and with two kinds in it `hw.perflevel` is wrong. `drivers/experimental/mt6893/mt6893_cpu_labels.cpp` adds it later, for programs.
`sched_big.h` gives threads a preference for one kind of core, once the driver asks for it with `malum_sched_big`.

After a broadcast TLBI and its DSB, a store of another core may still go to the old page: Arm's errata 4193791 for the A78 (CVE-2025-10263)
and 2441007 for the A55, both present in our revisions, r1p0 and r2p0. So `el1_only.py` puts Arm's workaround into every kernel: a second
TLBI and DSB after the first, for all 21 places. `pack.py` refuses a kernel where one is missing.
On the device it has started and run for a short time, with the desktop, Wi-Fi and the GPU, and without a fault. The WebGL aquarium was as fast as
before (one run each). It hasn't been through a long run, and all earlier runs that this file tells of were without it.

A small processor (MCUPM) sets clocks and voltages. Linux gives it a table and then only writes a row number for each
cluster; both stay over kexec. `pack.py --mhz A55[,A78[,PRIME]]`, or `macos.mhz=`, asks for the fastest row that is not above
the given clock. No other clock or voltage is ever requested, and without the option nothing is written. The loader prints
the firmware's state and the measured clock in any case.

Without Linux there is no table, and the loader leaves the clocks alone: `NOT USABLE` in its log is right then. With
`malum_cpu=1` the kext starts the firmware itself and then asks for the clocks of `--mhz`, 1400 MHz at most. After a warm
restart an old table may still be there, which the new firmware knows nothing of: an image made with `--from-bootloader`
clears its guard words, unless something says that a Linux ran since the reset.

Nothing slows the cores down with `--mhz` alone: keep it to about 1350 MHz. Eight busy cores at the top rows can heat the chip
above 82 C in about a second. Faster clocks are for `malum_cpu=1` ([malum-kext](../../../../drivers/README.md)), which starts
from these rows and falls back to them.

`pack.py --connsys-state` is for test images: the loader prints five power and bus registers that show whether Linux left
the Wi-Fi and Bluetooth subsystem running. It reads nothing inside that subsystem.

## Screen

Nothing here sets up a display. Linux's has to be left running: its driver must not shut the pipeline down at kexec,
so remove the `shutdown` hook of the `mediatek-drm` and `pwm-backlight` platform drivers first, with a small module.
`loader.c` then checks for the one 750x1334 plane that Linux shows, stops the command engine, points the plane at the
bootloader's second framebuffer, 0x7e7a0000, 3008 bytes per row, BGRA. If the display is off, the console is in RAM only.
`malum_display=1` in `--extra-args` adds the display driver for WindowServer (`drivers/README.md`, MT6893 display). It uses the
bootloader's other two framebuffers.

The panel is 750x1334 and mounted turned. XNU's text painter ignores the rotation it is given, so boot_args describe a
picture of 1334x750 in RAM instead, and `screen.c` copies it: pixel (x, y) goes to pixel (749 - y, x) of the panel.

- The picture is after the RAM disk and below topOfKernelData, so the kernel never hands out its pages and has it mapped
  already, cacheable. The panel is mapped write-combined, so there is no cache to clean.
- The copy happens in `vcputc_options`, before it releases its lock, so cores that print at the same time take turns. A character is on the panel when the call that
  prints it returns. No timer or thread is involved, so a hang or panic cannot hold back the lines before it. If a panic
  interrupts the console itself, on any core, its text takes over the lock after 0.1 s.
- A character copies up to three cells. A full screen scrolls by 12 rows at once, because each scroll copies everything.
- `read_log.py` prints how many copies there were and what they cost. Panic report, line wraps and escape sequences were
  tested in QEMU.

`pack.py --screen portrait` lets the kernel draw straight to the panel: upright with the A, B, X and Y buttons at the
bottom. `--screen pattern` leaves up a landscape test picture: an arrow that points up, red top left, green top right,
blue bottom left, yellow bottom right. `--screen off` does not touch the display. QEMU has the same picture and panel in
its memory.
`--backlight LEVEL` (0 to 255) sets the brightness in the loader; without it, it stays as it was. `--from-bootloader` is for a
start without Linux before it. The bootloader leaves the panel lit, so without `--backlight` it stays at full brightness.

## After a panic, a hang or a freeze

The RAM console survives a reset, but the loader clears it for the next run. If the last run did not end well, the loader first
keeps the reason and the last lines in 16 KiB of their own, at 0x2000f8000. macOS then writes them to
`/Library/Logs/Malum-crash-reports.txt`, the newest report first, at most 96 KiB. A kernel that panics writes to no disk. If Linux
starts next, `sudo python3 crash_report.py` prints the same, before macOS runs again and after.

The reasons: a kernel panic, a power off by the safety layer, a restart because the desktop stood still (`malum_unfreeze`), the
run limit, the watchdog after its thread or all threads stopped, or a reset before the kernel had set up the watchdog. A power cut
leaves nothing.

A line is kept only if it begins with a known word. Lines of the radios, the keyboard and other programs are left out, and
addresses of radios and what follows words like "ssid" or "password" are removed. `read_log.py` prints everything: do not publish that.

If macOS ends badly while it writes the file, it does not try that report again. `malum_report=0` writes no file.

## Starting from a disk

`boards/experimental/retroid-pocket-4-pro/boot/build_mt6893_image.py` and `fill_mt6893_image.py` build the disk of a full macOS 27.3.1 on a Mac: 48 GiB with
4096-byte blocks, first the iSC container, then the main one. The disk is meant to lie inside one partition of the
card (drivers/README.md). `pack.py --root system` starts from its volume with the System role, whatever number it gets.
Give all trust caches of the OS image and the cryptexes at once, they are merged. The full system runs from such a disk on the device, on
the internal storage.

```bash
python3 boards/experimental/retroid-pocket-4-pro/boot/pack.py --target qemu-disk --timer-hz 13000000 --root system --kernel KC --trustcache OS.trustcache \
  SYSTEMOS.trustcache APPOS.trustcache --extra-args malum_clock24=1 --out build/work/full-qemu.img
qemu-system-aarch64 -nic none -M virt,secure=on,gic-version=3,msi=gicv2m,highmem-ecam=off -cpu cortex-a55,cntfrq=13000000 -m 8G -display none \
  -kernel build/work/full-qemu.img -drive if=none,id=hd0,file=DISK,format=raw,snapshot=on \
  -device virtio-blk-pci,drive=hd0,disable-legacy=on,logical_block_size=4096,physical_block_size=4096
```

`--timer-hz` and `cntfrq` give the guest the device's timer; both or neither. QEMU's own 62.5 MHz hides faults of the device, or makes
others: parts of macOS assume Apple's 24 MHz, see `malum_clock24` in [malum-kext](../../../../drivers/README.md).

This needs the kext (`build_mt6893_kext.py`, before `el1_only.py`): its NVRAM controller, in memory only, publishes the `IONVRAM`
resource that Apple's services wait for.

## Starting macOS from the card

A partition of its own holds two kernel images from `pack.py`, each with its size, SHA-256 and loader arguments, and a
small record of what to start. `image_store.py` writes the older image and its header last, so one good image is always left. The
partition is found by its GPT number, never by its position or name.

```bash
python3 start/image_store.py format DISK --partition NUMBER
python3 start/image_store.py put DISK macos-mt6893.img --name first --args "macos.cpus=f"
python3 start/image_store.py next DISK macos        # once; "set DISK --standard macos" for good
```

Linux is the standard. For two seconds at the start, holding Vol-Down takes the other system. A start of macOS is counted before it
happens. The kext marks a restart or power-off that it completed in the RAM console (`RL_END`). If the last start did not end like that,
or two starts were counted without a good end, Linux starts. Linux also starts if the card, the table, the record or both images are
damaged.

There are two ways to use it:

- `start_macos` runs in the RAM disk of the Linux that the bootloader starts. It checks the image, adds the time and the sensor
  record of `thermal_handover.py`, and uses kexec. It refuses above 60 C. Nothing is flashed.
- The first stage lies behind Linux in the same boot image, and Linux's first instruction leads to it. It reads the card with the
  kext's own SD, I2C and power chip drivers, with the MMU off, and starts the loader or puts the instruction back and starts
  Linux. An exception in it starts Linux too. If it hangs, the watchdog resets, and the next start is Linux.
  `pack_stage1.py --boot-image` builds the boot image; it does not flash it.

`start_macos` needs a Linux kernel with `CONFIG_KEXEC_FILE`.

Tested in QEMU, with a small stand-in for macOS: both ways start it with the right arguments, and every failure above ends in Linux,
except the watchdog's reset.

On the device I have only run the first stage. It starts Linux by default and macOS when that was chosen for one start, and it reads the card with the
kext's drivers. Not seen on the device: holding Vol-Down, a damaged image, a card that doesn't answer, macOS as the standard, a restart from macOS back into
macOS.

An image for it needs `pack.py --from-bootloader`. The drivers then set up what Linux used to: see
[Without Linux](../../../../drivers/README.md#without-linux). **Flashing the boot partition can leave you with a device that doesn't start.** Keep a copy
of it and know your way back first.

## Build

After `extract_ipsw.py --ramdisk` and `malum_xlate.py` (see [malum-xlate](../../../../core/kernel/README.md)):

```bash
python3 core/kernel/inject_el1_shim.py --mpidr-16bit --kc-out build/work/vma2_mt.img
python3 boards/experimental/retroid-pocket-4-pro/boot/el1_only.py build/work/vma2_mt.img build/work/vma2_mt_el1.img
python3 boards/experimental/retroid-pocket-4-pro/boot/pack.py --kernel build/work/vma2_mt_el1.img --trustcache TRUSTCACHE \
  --ramdisk RAMDISK --out build/work/macos-mt6893.img      # --target qemu for QEMU's virt machine, 8 GB of RAM
```

`RAMDISK` is the bare APFS volume, without the partition table that `extract_ipsw.py` adds. On the device, as root:
`kexec -s -l macos-mt6893.img --command-line="macos.time=$(date +%s)" && systemctl kexec`. Without `macos.time`
the clock starts at the time of the build. Then, once Linux is back, `python3 read_log.py`.

macOS gets all memory that is not the firmware's. A RAM disk over 128 MB does not fit before the first hole: `pack.py` then takes the
old layout, 2.9 GiB in one piece (`--ram small`). `malum_ram_test=1 malum_ram_only=1` tests the memory, shows the result and restarts.

Linux's shutdown stops the fan and cuts its power. `loader.c` turns it on again, and the kext drives it if
it can trust the temperature sensors, for which it needs a value from the chip's fuses that only Linux has:

```bash
kexec -s -l macos-mt6893.img --command-line="macos.time=$(date +%s) $(python3 thermal_handover.py)" && systemctl kexec
```

Every image for the device has the safety layer, unless `pack.py` is told otherwise:

| `--safety` | Boot argument | |
|---|---|---|
| `on` (default) | `malum_safety=1` | The fan follows the temperature. Heat, an empty battery or no temperature sensors switch the power **off**: only the power button brings the device back. |
| `night` | `malum_safety=2` | For runs that nobody watches: the fan at 40 % at most (`--fan-max`), and what would switch off is only reported. Nothing protects the device but the run limit, so keep that short and the load low. |
| `none` | none | No fan and no protection, for short runs on one core. |

`malum_safety=` in `--extra-args` does the same by hand; `malum_safety=0` switches the watching off, with the fan at full speed. `pack.py`
warns about a device image without protection that has several cores or a run limit over 300 s. A core mask given to kexec is not checked.

The fan starts at 30 % if this record is whole, all of the chip is below 50 C and the board below 42 C, else at full speed.
Without the record it stays there. With `--safety night` nothing, not even heat or a failed
sensor, makes the fan faster than its limit. The value belongs to one device; do not publish it. What the kext does with it is in
[malum-kext](../../../../drivers/README.md#mt6893). Tried on the device: the readings, full speed without the record, and the
power off by heat, by missing sensors, and with a hanging stop.

For USB, build the kext first and give `pack.py` its `build/mt6893-kext/usb.json` with `--usb`: that adds the device tree
nodes of the PCIe bridge through which Apple's driver finds the controller. Images without it leave USB alone.

The watchdog can wait 31 seconds. The kernel restarts it when it switches threads, at most once a second, so a kernel
that hangs, spins or panics is reset within 31 seconds. A healthy one is reset at its run limit, 300 seconds after the
loader started. `pack.py --run-limit SECONDS` changes that; 31 turns the restarts off. `pack.py --test hang:SECONDS` or
`--test panic:SECONDS` breaks the kernel on purpose, `--test panic-console:SECONDS` while it holds the console's lock.

To trace, give both `el1_only.py` and `pack.py` `--trace`. `el1_only.py --trace-calls START:END` also records every call
made from that range of kernel addresses, `--trace-entry ADDRESS` every entry to one function. Both keep the last 128
records instead of the first, as `--trace-last` does alone. A timer tick's record shows where the core was, and is
replaced by the next record. On the device the second core adds the interrupt controller's state. In QEMU a trace image
needs `-smp 2` for its second core.

The console lives at 0x2000e0000, in memory that the device's Linux device tree reserves. Do not use these images on
another device.

# MediaTek MT6893 (Retroid Pocket 4 Pro)

Experimental. macOS 27.3.1 (26C91) does not boot on the device yet.

The vendor hypervisor keeps EL2, so Linux on the device runs at EL1. This port starts the kernel from Linux with kexec,
at EL1, and flashes nothing.

| File | What it does |
|---|---|
| `el1_probe.S`, `read_probe.py` | First test: records what EL1 may do, then resets |
| `el1_only.py`, `cave.S` | Replaces the kernel's HVC calls and Apple register accesses, and moves its serial console to RAM |
| `loader.S`, `loader.c`, `pack.py` | arm64 Image for kexec: puts the kernel and its boot data in place and starts it |
| `read_log.py` | Prints the RAM console after the watchdog has brought Linux back |
| `trace.S` | `--trace` build: early exceptions and panics, copied out by a second core. Does not work yet |

## Status

| Test | Result |
|---|---|
| QEMU, Cortex-A55, EL1, no EL2 stub, one core, restore RAM disk | Reaches Apple's restore environment in user space |
| Device: probe | Works. 16 KB pages, PSCI through SMC |
| Device: loader | Works. Copies and checks 466 MB, enters the kernel |
| Device: kernel | No output. Cause unknown |
| QEMU: `--trace` build | Fails. The monitor core does not run and the kernel panics before its console starts |

## Build

After `extract_ipsw.py --ramdisk` and `malum_xlate.py` (see [malum-xlate](../../malum-xlate/README.md)):

```bash
python3 malum-xlate/inject_el1_shim.py --mpidr-16bit --kc-out build/work/vma2_mt.img
python3 malum-boot/mt6893/el1_only.py build/work/vma2_mt.img build/work/vma2_mt_el1.img
python3 malum-boot/mt6893/pack.py --kernel build/work/vma2_mt_el1.img --trustcache TRUSTCACHE \
  --ramdisk RAMDISK --out build/work/macos-mt6893.img      # --target qemu for QEMU's virt machine, 8 GB of RAM
```

`RAMDISK` is the bare APFS volume, without the partition table that `extract_ipsw.py` adds. On the device, as root:
`kexec -s -l macos-mt6893.img && systemctl kexec`. The watchdog resets it after about 31 seconds.
Then `python3 read_log.py`.

The console lives at 0x2000e0000, in memory that the device's Linux device tree reserves. Do not use these images on
another device.

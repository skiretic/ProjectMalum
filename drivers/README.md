# malum-kext

IOKit drivers for the Pi 5's BCM2712 and RP1 hardware. We build them as freestanding C++20
(`-ffreestanding -nostdlib -Wall -Wextra -Werror`) and inject them into the macOS 27.2.1 XNU kernelcache.

The code that any board can use is in `core/kext/`, a chip's drivers are in a folder here, and what only the Pi 5 has is in
`boards/raspberry-pi-5/kext/` ([docs/BOARDS.md](../docs/BOARDS.md)). The tables name files without their folder.

## Drivers

| File | What it does |
|---|---|
| `v3d71_hw.cpp/.hpp` | VideoCore VII (V3D 7.1) GPU: page tables, buffer allocation, IOSurface imports, queued CLE, TFU and CSD jobs, IRQ completion and recovery. |
| `malum_v3d_service.cpp/.hpp`, [v3d_jobs.h](v3d71/v3d_jobs.h) | `MalumV3DAccelerator`: the request layouts shared with Metal, completion sequences, queue stats and scanout ownership. Selector 9 returns a framebuffer generation in word zero. |
| `display_bcm2712.cpp`, `display_edid.cpp`, `hdmi_kms_bcm2712.cpp` | HDMI display: IOMobileFramebuffer, EDID and CEA timings, hot-plug, independent HDMI outputs, HVS cursor and direct scanout. Only display planes can use the larger 4096 × 2160 × 4 DMA allocation limit. |
| `sdhci_bcm2712.cpp/.hpp` | SD card (SDHCI / eMMC2). An `IOBlockStorageDevice` subclass for the microSDXC holding the APFS root (`Macintosh HD` + `Data` volume group + System Cryptex). |
| `nvme_bcm2712.cpp`, and in `core/kext/` `nvme_drive.hpp`, `nvme_drive_code.hpp`, `nvme_msix.hpp`, `nvme_smart.hpp`, `nvme_smart_uc.cpp/.hpp` | NVMe 1.4+ on PCIe1 as an `IOBlockStorageDevice`: 64-bit PRP DMA, TRIM/DSM, CSTS.CFS reset recovery, periodic SMART telemetry in the IORegistry. There's also an `IOUserClient` for `NVMeSMARTLib.plugin` (client type 12, selectors 0/1/5/18, `copyout` checked). |
| `pcie_bcm2712.cpp/.hpp` | PCIe1 root complex bring-up for the external PCIe connector when the bootloader left it down: resets, windows, 54 MHz PHY setup, PERST# and link training, then BAR0 assignment. It follows the BCM2712 path of Linux `pcie-brcmstb.c` (raspberrypi/linux rpi-6.12.y). The generation comes from `pi5_pcie_gen=1..3`, else `dtparam=pciex1_gen`, else Gen 2. |
| `pcie2_diag.hpp`, `pcie2_diag_log.cpp/.hpp` | PCIe2 (the RP1 link) diagnostics, read-only. Logs the root complex's status, MISC/UBUS control and timeouts, AXI error data and QoS maps, the root port's command and status, the PCIe capability control/status registers and AER, as `[MALUM-PCIE2]` lines, once before the RP1 drivers start and once after. A summary line says whether UBUS error replies are suppressed (if not, an RP1 fault can become an SError) and whether any error bits are latched. The snapshot code only gets a read method, so it can't write. Off with `malum_pcie2_diag=0`. |
| `cpu_report.cpp/.hpp` | CPU operating points. Publishes the ARM frequency operating points (`voltage-states5-sram` on `IODeviceTree:/pmgr`) and an `IOStateReporter` (`MalumCPUClock`, `CPU Stats` / `PCPU`) that updates on every ARM clock acknowledgement, so Activity Monitor and Stats see all 4 cores and the live clock. |
| `vc_mailbox.cpp/.hpp` | VideoCore property mailbox: firmware clock control (`V3D` and `ARM` frequency), `gencmd` queries, power domains, die temperature, framebuffer allocation and a 1 s thermal watchdog that also runs the fan. |
| `hdmi_ddc.cpp` | The HDMI ports' control buses: EDID reads and SCDC writes, one transfer at a time. |
| `fan_pi5.cpp`, `fan_control.hpp` | The fan (RP1 PWM1 channel 3 on GPIO45, 50 MHz crystal clock) and its policy: modes, curve, target temperature, stall and temperature-failure handling. |
| `sysinfo_pi5.cpp/.hpp` | Board detection. Tells Pi 5, CM5 (eMMC/Lite), Pi 500 and Pi 500+ apart by firmware board revision, and publishes the LPDDR4X MR5 vendor, SPI EEPROM bootloader version, product/SoC names and Cortex-A76 cluster properties to `IODeviceTree`. |
| `firmware_fdt.hpp`, `fdt_cooling.hpp`, `fdt_console.hpp` | A bounded, freestanding FDT v17+ reader for the firmware DTB handed over in `/chosen/firmware-fdt`, plus fan and console route discovery. |
| `boot_device.cpp/.hpp`, `partition_map.hpp`, `storage_props.hpp`, `storage_media.hpp`, `block_io.hpp` | Root disk selection. Reads `/chosen/bootargs` (`root=PARTUUID=`) and `/chosen/bootloader` (`boot-mode`) from the firmware FDT, installs `/chosen/root-matching`, holds back non-startup SD/NVMe/USB disks until the startup disk's Data volume is mounted and publishes `/chosen/boot-uuid`. |
| `eth_rp1_macb.cpp/.hpp`, `eth_tx.hpp`, `link_state.hpp` | RP1 gigabit Ethernet (`en0`). Cadence GEM with 64-bit SG DMA (512 RX / 1024 TX descriptors in 16 KiB uncached rings), an 8-slot TX bounce pool, SG splits at page boundaries, bounded reclaim-wait backpressure, hardware checksum offload and BCM54213PE link state over MDIO. The `EthTx*` counters on `MalumPi5Status` break TX stats down by reason. |
| `usb_storage_rp1.cpp/.hpp`, `usb_attachment.hpp`, `usb_bulk_storage.hpp` | RP1 USB mass storage: lock-free hot-unplug lifecycle (`Attachment`), BOT 1.0 framing with retry and reset recovery, chunks capped at 120 KiB on USB 2.0 and 256 KiB on SuperSpeed. Starting macOS from a USB drive is in the code, but hasn't been tried. |
| `rtc_bcm2712.cpp/.hpp` | `IORTC` backed by the DA9091 PMIC RTC through VideoCore mailbox tags: read and set the epoch, the alarm, and the RTC battery voltage. |
| `smc_pi5.cpp/.hpp`, `smc_keys.hpp`, `pmic_rails.hpp` | An `AppleSMC` subclass (`MalumPi5SMC` / `MalumPi5SMCClient`, selector 2) and Apple silicon-style `IOHIDEventService` thermal sensors (`0xFF00/0x0005`). They expose SoC and NVMe die temperatures, the DA9091 PMIC `VDD_CORE` voltage and current, all 14 PMIC rails on `MalumPi5Status`, and the RP1 PWM1 fan RPM (read-only). Malum's fan controller and overclock safeguards stay in charge. |
| `header_rp1.cpp/.hpp`, `rp1_bus.cpp/.hpp`, `serial_pl011.cpp`, `RP1IO.h` | 40-pin header (GPIO, I²C1, SPI0, UART0..4), opt-in with `malum_header=1`. GPIO bank 0 with BCM2712 MIP0 MSI-X edge interrupts, a DesignWare I²C1 polling master, a DW APB SSI SPI0 master, PL011 UART0..4 as `IORS232SerialStreamSync` (`/dev/cu.rp1-uart*`), a root-only `MalumRP1IOClient` user client (`RP1IO.h` + `drivers/rp1/tools/malum-header-io.c`), and target discovery from the firmware FDT. |
| `radio_policy.hpp`, `radio_pins.cpp/.hpp` | Which Wi-Fi and Bluetooth path a boot takes, the Wi-Fi restart budget, and the lock for the GPIO and pin registers that Wi-Fi, Bluetooth and the power button share. |
| `bt_serial_port.cpp/.hpp`, `serial_stream.hpp` | macOS's side of Bluetooth: an `IORS232SerialStreamSync` named `BLTH` (`/dev/cu.BLTH`), the answers for `BlueTool`, and `kern.hv_vmm_present=0` for `bluetoothd` only. A chip driver plugs in below it with a `SerialBackend`. |
| `bt_radio.hpp`, `bt_hci_port.cpp/.hpp`, `bt_packets.hpp`, `bt_link_stats.hpp` | The line between that port and a chip driver that carries whole HCI packets (`HciRadio`). Vendor commands of macOS are answered here: they mean a Broadcom chip. |
| `bt_sim_controller.cpp/.hpp`, `bt_sim.cpp/.hpp` | A simulated controller behind `HciRadio` (`--sim-bt`), which hears one classic keyboard and one Low Energy sensor. |
| `bluetooth_cyw43455.cpp/.hpp`, `bt_h4.hpp`, `bt_uart.hpp`, `bt_hci.hpp`, `bt_address.hpp`, `radio_boot_data.hpp` | CYW43455 Bluetooth, on unless `malum_bt=0`. BCM2712 C0/D0 pinctrl, `BT_ON` (GPIO 29) power sequencing, 16550A `uarta` at 3 Mbps, the external `BCM4345C0.hcd` downloaded from boot RAM (`malum_pack.py --bt-hcd`), `IORS232SerialStreamSync` (`BLTH` → `/dev/cu.BLTH`) with a `BlueTool` probe shim, plus a per-process `kern.hv_vmm_present=0` override for `bluetoothd`. |
| `pwrbtn_bcm2712.cpp/.hpp` | Power button, `MalumPi5PowerButton`. It's an `IOHIDEventService` built like the stock `AppleVirtualPlatformButtons` (from Pectin). An `IOTimerEventSource` on its own work loop samples the on-board/J2 button (gio bank 0 pin 20, active-low), debounces it (50 ms) and sends one Consumer/Power (`0x0C/0x30`) key event per edge, so loginwindow applies the Mac power-button policy. A button held at boot is never reported. Boot args: `pi5_pwrbtn=0/1/2` (off/on/observe), `pi5_pwrbtn_debounce_ms`, `pi5_pwrbtn_poll_ms`. The PMIC's long-press hard power-off doesn't use this pin. |
| `shutdown_pi5.cpp/.hpp`, `quiesce_policy.hpp` | Shutdown quiesce. `build_malum_kext.py` makes the shim's `halt_all_cpus()` call it, after the filesystems are unmounted and while the drivers are still alive. Before PSCI powers off or resets, it stops RP1 Ethernet DMA (GEM THALT, then TX and RX off), halts both RP1 xHCIs and sends the NVMe a normal shutdown (CC.SHN). Off with `malum_quiesce=0`. |
| `watchdog_bcm2712.cpp/.hpp` | The hardware watchdog: a frozen Pi restarts after 15 seconds. An interrupt and a kernel thread feed it; the header says what counts as frozen. |
| `wifi_native.cpp/.hpp`, `wifi_native_*`, `wifi_sdio_*`, `cyw43455_*` | The macOS Wi-Fi menu, the default. A dead SDIO link or halted firmware restarts the chip up to three times in a row (`radio_policy.hpp`). Its own BCM2712 SDIO2 + DAT1 IRQ (`GIC SPI 274`), CYW43455 FullMAC firmware/CLM/NVRAM handed over in `/chosen/pi5-wifi-firmware`, `IO80211Controller`/`IO80211InfraProtocol`/`IOSkywalk` + WCL scan and join, and an in-driver IEEE 802.11i WPA2-PSK supplicant for the 4-way and group handshakes. The firmware stays out of the repo. |
| `wifi_radio.hpp`, `wifi_radio_join.cpp`, `wifi_80211.hpp`, `wifi_abi.py` | The line between macOS's side of Wi-Fi (`wifi_native_*`) and a chip: `RadioDevice` and `RadioLink`. `cyw43455_radio.cpp` is the Pi 5's, `wifi_sim_*` a simulated one for tests. `wifi_abi.py` compares the parts of Apple's Wi-Fi code that the driver relies on with the examined ones and stops the build when the kernelcache differs. |
| `apple_usb.cpp/.hpp`, `apple_usb_bridge.hpp`, `xhci_handoff.hpp`, `apple_usb_patches.py`, `apple_usb_dt.py` | Apple's USB stack, experimental (`--apple-usb`). Hands both RP1 xHCIs to Apple's `AppleUSBXHCIPCI` through the `vma2` virtual PCIe bridge: emulated config space, an INTx resolver, RP1 MSI-X edge interrupts (or a polled GIC pend), DWC3 host setup with a bounded handoff, RC_BAR4 DMA addressing, write-combined rings and non-coherent `IODMACommand` for data. A controller that doesn't come back from reset, lacks AC64 or has an out-of-range runtime block stays offline and its `AppleUSBXHCIPCI::start` returns false. The MSI-X interrupts and the handoff come from Pectin PR #19 (Cosmo). On hardware, full-speed HID works on the polled path so far. Details in [`docs/APPLE-USB-STACK.md`](../docs/APPLE-USB-STACK.md). |
| `rp1_msi.cpp/.hpp`, `rp1_interrupts.hpp` | RP1 MSI-X to MIP0 router, shared by the 40-pin header and the Apple USB path: message window (RC_BAR7), MSI-X table, APBS trigger mode, MIP0 masks and the EL2 SPI relay, plus firmware-FDT checks for the MIP0 wiring and the two RP1 USB hosts. From Pectin PR #19 (Cosmo). |
| `mt6893_entry.cpp`, `mt6893_nvram.cpp`, `mt6893_msdc.cpp`, `mt6893_msdc_proto.hpp`, `mt6893_write_window.hpp`, `mt6893_sd_power.cpp/.hpp`, `mt6893_sd_power_proto.hpp`, `mt6893_audio.cpp`, `mt6893_audio_policy.hpp`, `mt6893_audio_hw.cpp/.hpp`, `mt6893_audio_front.hpp`, `mt6893_audio_path.hpp`, `mt6893_audio_jack.hpp`, `mt6893_audio_jack_sim.hpp`, `mt6893_audio_island.hpp`, `mt6893_audio_recording.hpp`, `mt6893_audio_afe.hpp`, `mt6359_playback.hpp`, `mt6359_plug.hpp`, `mt6893_microphone.hpp`, `mt6893_audio_test.cpp/.hpp`, `mt6893_audio_steps.hpp`, `mt6893_clock24.cpp/.hpp`, `mt6893_clock24_code.hpp`, `mt6893_objc_cache.hpp`, `find_clock_constants.py`, `find_clock_code.py`, `mt6893_usb.cpp`, `mt6893_usb_dma.cpp`, `mt6893_ufs.cpp`, `mt6893_ufs_host.hpp`, `mt6893_ufs_kernel.hpp`, `mt6893_ufs_power.hpp`, `mt6893_flashlink.hpp`, `ufs_*.hpp`, `mt6893_usb_bounce.hpp`, `mt6893_usb_proto.hpp`, `mt6893_hid.cpp/.hpp`, `mt6893_pad.cpp`, `mt6893_pad_proto.hpp`, `mt6893_touch.cpp/.hpp`, `mt6893_touch_proto.hpp`, `mt6893_backlight.cpp/.hpp`, `mt6893_backlight_proto.hpp`, `mt6893_vmm.cpp`, `mt6893_buttons.cpp`, `mt6893_orientation.hpp`, `mt6893_guide.cpp/.hpp`, `mt6893_guide_proto.hpp`, `build_mt6893_kext.py` | MediaTek MT6893 (Retroid Pocket 4 Pro), separate kext. microSD on MSDC1 as an `IOBlockStorageDevice`, read-only by default: 3.3 V High Speed or DDR50 at 1.8 V; polled 36-bit descriptor DMA. The USB 2.0 port through Apple's own xHCI driver. The built-in gamepad as a mouse and a keyboard, the touchscreen, the volume keys. An audio device for CoreAudio, so far on a simulation only. See [MT6893](#mt6893). |
| `gen_vma2_kpi.py` / `vma2_kpi.hpp` | KPI linker generator. Pulls 392 XNU KPIs and 196 IOKit vtable slot offsets (AppleSMC, IOHIDEventService, IOUserClient, IOReporter, IORS232SerialStreamSync, IOAudioFamily and IO80211/IOSkywalk among them) straight out of your `vma2` kernelcache. |
| `build_malum_kext.py` | Builds and injects the kext. Compiles with per-file `-O2`/`-Os`/`-Oz` + `-fno-unroll-loops`, links with `ld.lld` into FairPlayIOKit's RO (`256 KiB @ 0xfffffe0008d2c000`), RX2 (`188 KiB @ 0xfffffe0008d6c000`, Wi-Fi and Bluetooth code), add-on slot (`64 KiB @ 0xfffffe0008d9b000`, empty, `addon_slot.h`), RX (`444 KiB @ 0xfffffe0008db4000`) and RW (`24 KiB @ 0xfffffe000ad8e000`) regions and into the padding at the end of `__DATA` (RW2, `15 KiB @ 0xfffffe000ae20340`, zero-initialised data of the files in `FAR_BSS_SOURCES`), checks each region's bounds and that no other kext owns it and patches the `bsd_init` entry hook. Takes `--brk-test-ro`. |

## Pi 5 boot arguments

These are the kext's defaults. Your packed image can already set some, like `malum_sdhci_rw=1`.

| Argument | Default | Effect |
|---|---|---|
| `malum_pi5` | `0` | `1` runs the Pi hardware stages before root discovery. |
| `malum_bootdev` | `1` | `0` turns off firmware-FDT `root=PARTUUID` matching and holding back non-startup disks before root. |
| `pi5_arm_mhz` | `0` | ARM target in MHz. Zero picks the firmware maximum. Positive values are clamped to the firmware limits. |
| `pi5_v3d_mhz` | `0` | V3D target in MHz. Same limits and same zero rule as ARM. |
| `malum_cpu_report` | `1` | `0` turns off CPU operating-point reporting (`IODeviceTree:/pmgr` `voltage-states5-sram` and the `MalumCPUClock` `IOStateReporter`). |
| `malum_dvfs` | `0` | `1` turns on the Cortex-A76 idle-to-boost DVFS governor. It boosts up to `pi5_arm_mhz` (or the firmware max), respects the 82 °C thermal drop and leaves the fan's overclock safeguard alone. |
| `malum_dvfs_ms` | `100` | Governor sampling period in ms (`20`–`1000`), with `malum_dvfs=1`. |
| `malum_dvfs_up` | `50` | Load on the busiest CPU, in percent (`10`–`95`), that boosts to the ceiling, with `malum_dvfs=1`. |
| `malum_dvfs_down` | `50` | `sampling_down_factor`: how many periods to hold after a boost (`1`–`100`), with `malum_dvfs=1`. |
| `malum_fan` | Clock dependent | `pios` up to 2400 MHz ARM, `frosty` above that. You can also pick `pios`, `quiet`, `frosty` or `max`. |
| `malum_smc` | `1` | `0` turns off the `AppleSMC` subclass and the `IOHIDEventService` thermal sensors. |
| `malum_pmic_s` | `30` | How often to poll the DA9091 PMIC ADC (`pmic_read_adc`), in seconds. Minimum 5, `0` turns it off. |
| `malum_nvram` | `1` | `0` leaves out the NVRAM controller (`MalumNVRAM`) that lets macOS publish `IONVRAM`, and with it the store below. |
| `malum_nvram_store` | `1` | `0` neither restores nor saves NVRAM variables, so they last until the next restart. Otherwise they are kept in `PI5NVRAM.BIN` on the startup disk's boot partition, if that file exists (see [INSTALL.md](../docs/INSTALL.md#nvram)). `ioreg -n MalumNVRAM` shows `MalumNVRAMStore`: `on`, or why not. |
| `malum_led` | `activity` | Pulses ACT dark on SD and NVMe requests. `steady` keeps the firmware level, `off` holds the opposite level. |
| `malum_rtc_charge` | No write | A positive decimal voltage in µV, clamped to the firmware range, or `max` for the firmware ceiling. Read the battery warning below. |
| `malum_sdhci_mhz` | `200` | SD bus speed limit in MHz, 1–200. Anything outside that range means 200. |
| `malum_sdhci_rw` | `0` | `1` allows writes through the SD block device. |
| `malum_sdhci_no_uhs` | `0` | `1` skips the 1.8 V UHS pass and stays at 3.3 V. |
| `malum_sdhci_no_dma` | `0` | `1` uses programmed I/O for SD transfers. |
| `malum_sd_direct` | `1` | SD transfers use DMA straight into the caller's buffer when its pages line up on cache lines. `0` copies everything through the 512 KiB bounce buffer, `2` only writes. |
| `malum_sd_irq` | `1` | An SD transfer polls for 20 µs, then sleeps until the controller interrupts. `0` polls for the whole transfer, which keeps one core busy. If the interrupt goes missing three times in a row, the driver polls again by itself. On `MalumPi5Status`, `SdInterruptDriven` shows which one is in use, `SdSleeps` counts the sleeps and `SdWaitsPolled` the waits that ended without one. |
| `malum_sd_retune` | `1` | SD error recovery after init. A CRC or timeout error at SDR104 or SDR50 re-runs CMD19 tuning before the retry. Two re-tunes with no good transfer in between, a tuning run that doesn't lock, or three errors at DDR50 drop the bus one step (SDR104 → SDR50 → DDR50 → HS). An error that the card itself reports, such as a protected or worn-out block, is retried but never changes the speed. `BusMode`, `BusRetunes` and `BusSpeedStepDowns` on `MalumPi5SDHCI` show what happened. `0` keeps the old three plain retries. |
| `malum_sd_bench` | `0` | `1` runs an 8 MiB sequential read benchmark during SD init. |
| `malum_sd_removable` | `0` | `1` reports the startup microSD as removable/ejectable and logs `gio_aon[5]` insert/remove changes. That's presence only: the startup card is never re-initialized. |
| `malum_sd_hotplug` | `1` | When the startup disk isn't on the SD card: after root, watch SD_CDET_N (pull-up applied on `aon_gpio5`), bring up and publish an inserted card, unpublish it and power the slot off when it's removed, and support Eject. Hot-inserted cards follow `malum_sdhci_rw` (read-only by default). `0` turns this off. |
| `malum_sd_sysinfo` | `0` | `1` publishes the microSD reader for System Information > Card Reader: a registered `MalumPi5SDXC` (an `AppleSDXC`) with an unregistered `MalumPi5SDXCSlot` child carrying `Card Present` and `Card Characteristics` (type, product, manufacturer, date, revision, SD spec version, serial). Loads Apple's AppleSDXC kext for its classes. The block device does not move. |
| `malum_gpt_repair` | `0` | **Writes SD sectors 0 and 1**, whatever `malum_sdhci_rw` says. Only set it to `1` to recover a missing protective MBR and primary GPT signature from a valid backup header. |
| `malum_sdhci` | `1` | `0` never starts the microSD driver: no card is read, written or shown, not even one inserted later. |
| `malum_netdisk` | `0` | `1` attaches a disk image served by [`pi5_netdisk_server.py`](../malum-bmc/host/pi5_netdisk_server.py) on another computer, over the Pi's Ethernet port, as an extra disk after root. `2` makes it the startup disk: `root=PARTUUID=` in `cmdline.txt` must name its APFS partition, the microSD driver is never started, and macOS waits while the server is away. SSH and everything else keep working on the same cable. |
| `malum_netdisk_ip`, `malum_netdisk_server` | `0xC0A84D03`, `0xC0A84D01` | IPv4 addresses of the network disk client (its own address, not en0's) and of the server, as hex numbers: 192.168.77.3 and 192.168.77.1. |
| `pi5_pcie_gen` | `2` | PCIe generation 1–3 for NVMe link training when PCIe1 is down. Without it, `dtparam=pciex1_gen=<1..3>` in `config.txt` (firmware FDT `max-link-speed`) applies, and Gen 2 otherwise. If the firmware already trained the link (NVMe boot), we keep its speed. |
| `malum_nvme` | `1` | `0` skips Stage 2b PCIe1/NVMe bring-up, for boards with no NVMe HAT. |
| `malum_nvme_pollers` | `1` | How many NVMe I/O waiters poll the completion queue at once (1 to 63); the rest sleep until their command is done. One suits the Pi's 4 cores. Raise it where an XNU thread wakeup costs much more than a poll. |
| `malum_nvme_irq` | `1` | `1` lets the NVMe waiter that polls the completion queue sleep until the drive's MSI-X interrupt, after 20 µs of polling. The interrupt is tested once with an admin command, and after every controller reset. If it does not arrive, or goes missing three times in a row, the driver polls again. `0` always polls. On `MalumPi5Status`, `NvmeInterruptDriven`, `NvmeSleeps` and `NvmeWaitsPolled` mean the same as the SD ones. |
| `malum_nvme_bar` | Unset | RK3588 only (experimental): the address of the NVMe drive's registers in the PCIe controller's window. The pack script puts it into the image. Without it, the drive is not used. |
| `pi5_nvme_hmb_mb` | `128` | Cap in MiB on the NVMe host memory buffer offered to DRAM-less controllers, never more than the controller's HMPRE. `0` turns it off. `HMBPreferredPages` and `HMBAllocatedPages` on `MalumPi5NVMeController` show what was asked for and what was allocated. |
| `malum_quiesce` | `1` | At halt and restart, before PSCI: stops RP1 Ethernet DMA, halts both RP1 xHCIs and sends the NVMe a normal shutdown (CC.SHN), then waits for CSTS.SHST up to the drive's RTD3E clamped to 1–10 s, or 5 s if the drive doesn't report one. `0` publishes no `MalumPi5Quiesce` service and shuts down the old way. |
| `malum_watchdog` | `1` | `0`, here or in `cmdline.txt`, leaves the hardware watchdog off, for example for a kernel debugger. |
| `pi5_pwrbtn` | `1` | Power button. `0` leaves the pin alone and publishes no service, `1` sends the macOS power key, `2` only logs and counts presses. |
| `pi5_pwrbtn_debounce_ms` | `50` | Power-button debounce, 10–200 ms. |
| `pi5_pwrbtn_poll_ms` | `20` | Power-button sample period, 5–25 ms. |
| `malum_bt` | on with firmware | `0` leaves the onboard CYW43455 Bluetooth off. It is on when the image carries `BCM4345C0.hcd` (added by `malum-install`, or `malum_pack.py --bt-hcd`): the H4 UART appears as `/dev/cu.BLTH` and `kern.hv_vmm_present` reads 0 for `bluetoothd`. Without the firmware nothing is touched. |
| `malum_bt_irq` | `1` | `0` makes the Bluetooth UART driver poll instead of using its interrupt. |
| `malum_wifi` | on with firmware | Unset: the macOS Wi-Fi menu (`IO80211`/Skywalk/WCL) when the image carries the CYW43455 firmware (added by `malum-install`, or `malum_pack.py --wifi-firmware-dir`, which accepts only the pinned Raspberry Pi OS set unless given `--allow-unpinned-wifi-firmware`), otherwise off. `off` turns Wi-Fi off. `legacy` uses the older `wifi_bcm43455.cpp` `en1` driver and the `malum-wifi` command. |
| `malum_wifi_fast` | `13` | Sum of the Wi-Fi speed options to turn on, `0` for none: 1 DDR50, 2 DMA, 4 DAT1 interrupt, 8 no sleep under load, 16 receive window 64, 32 power save off, 64 more packet buffers, 128 separate queues for voice, video and background packets. `255` is all of them. Measurements: [`docs/WIFI_PERF.md`](../docs/WIFI_PERF.md) |
| `malum_usb_level` | `1` | With `malum_usb=apple`, RP1 sends the xHCI interrupts as level-triggered MSI-X and waits for an acknowledge after Apple's handler. `0` uses edge messages, as before. |
| `malum_wifi_diag` | `0` | Sum of switches for finding out why Wi-Fi frames get lost: 1 logs the firmware's totals that changed every five seconds and every event of a join, 2 stops asking for the noise level, 4 leaves the retry limits at the firmware's 7 and 6 instead of 15, 8 turns Bluetooth coexistence off in the Wi-Fi firmware, 16 sends everything at 24 Mbit/s, 32 answers scans with nothing while connected. None changes the transmit power. |
| `malum_wifi_wpa3` | `0` | `1` offers WPA3-Personal to macOS and joins WPA3-only networks. Not tried on a Pi yet; see [`docs/WIFI_PERF.md`](../docs/WIFI_PERF.md) |
| `malum_usb_quirks` | `1` | Programs the Pi 5 device tree's DWC3 settings on both RP1 xHCIs: AXI pipe limit 8 (field value 7), TX threshold of 2 packets with burst 8, park mode off for SS, HS and FS/LS, enhanced FS NAK handling, and no receiver detection in P3. `0` goes back to the earlier register values (pipe field 8, no quirk bits). |
| `malum_xhci_irq` | `0` | Opt-in RP1 xHCI MSI-X wakeup mode (`1` enables; default `0` keeps polling until verified on Pi 5 hardware). When enabled, checks the firmware FDT USB interrupt mask, quiesces controller state before routing (default edge; see `malum_xhci_irq_level`), self-tests both controllers with a No-Op command TRB, and falls back to polling on self-test failure, missed interrupts, or an empty-ISR storm. |
| `malum_xhci_irq_level` | `0` | With `malum_xhci_irq=1`, selects RP1 MSI-X trigger mode for xHCI0/xHCI1: `0` uses edge-triggered MSI-X matching Pi 5 `rp1.dtsi`; `1` uses level-triggered MSI-X with APBS acknowledge after MMIO readback. |
| `malum_eth_irq` | `1` | The Ethernet worker sleeps until the GEM's interrupt. The interrupt is tested when the port starts; if it does not arrive, the worker polls. `0` makes it poll always. `MalumEthInterruptDriven` in `ioreg -r -n ethernet` says which is in use, next to the packet, drop and wakeup counters. |
| `malum_eth_tso` | `1` | macOS hands over TCP frames of up to 64 KiB and the driver cuts them into segments, with checksums from the GEM. `0` leaves the cutting to macOS. |
| `malum_eth_txkick` | `1` | Restarts the Ethernet transmitter when it sits idle with frames still queued. `EthTxRestarts` on `MalumPi5Status` counts the restarts. `0` leaves it alone. |
| `malum_pcie2_diag` | `1` | Logs the PCIe2 (RP1 link) root-complex control, timeout, link and AER registers before and after the RP1 drivers start, as `[MALUM-PCIE2]` lines. It only reads. `0` skips it. |
| `malum_usb` | Malum xHCI | `apple` leaves the controllers to AppleUSBXHCIPCI with RP1 MSI-X interrupts and polls any controller whose MSI-X setup fails. `apple-poll` does the same with 1 ms polling only. `malum_pack.py --apple-usb-layout` sets `apple` unless `--extra-args` says otherwise. Both need the [Apple USB build and device tree](../docs/APPLE-USB-STACK.md). |
| `pi5_v3d_irq` | `1` | Enables V3D hub and core interrupts from the packed device tree. |
| `pi5_v3d_irq_spin` | `200` | How long to spin before waiting for an interrupt, in microseconds. |
| `pi5_v3d_qspin` | `60` | Queue worker spin time in microseconds. |
| `pi5_v3d_wspin` | `50` | Completion waiter spin time in microseconds. |
| `pi5_v3d_pipe` | `1` | Lets compatible jobs overlap binning and rendering. |
| `pi5_v3d_d4` | `1` | Skips redundant cache maintenance for buffers with no CPU mapping. |
| `malum_bo_cache` | `1` | GPU buffers are cached for the kernel from the start. `0` allocates them uncached, as older versions did: clearing a new buffer is slow. `V3DBuffersCleared`, `V3DBuffersClearedBytes` and `V3DBuffersClearUs` in the GPU's `PerformanceStatistics` count the clearing. |
| `malum_bo_bench` | `0` | `1` measures allocating, clearing, reading and writing 1, 8 and 32 MiB buffers in both modes once at startup (`[malum:bo]` lines). |
| `pi5_v3d_mmu_fatal` | `0` | `1` fails a job on any GPU MMU fault. At `0`, binning and rendering run past page-table-invalid faults (counted as `V3DSoftMmuFaults`, the newest one in `V3DSoftFaultJob`, `Address`, `Buffer` and `Flags`); see `v3d_mmu_fault.hpp`. `V3DLastFailure` and its `Job`, `Address`, `Buffer` and `Us` describe the last job that failed, also at a timeout; `v3d_jobs.h` explains the bits. |
| `pi5_v3d_selftest` | `1` | Runs TFU and compute diagnostics during GPU init. |
| `malum_header` | `0` | `1` turns on the RP1 40-pin header drivers (GPIO, I²C1, SPI0, UART0..4) for the interfaces enabled in the firmware FDT. |
| `malum_hdmi_audio` | `0` | `1` publishes the HDMI audio output (LPCM in stereo, 5.1 and 7.1 at 32 to 192 kHz, 16 bit: what the monitor's EDID lists and the video mode has room for) as a CoreAudio device. Clean-room driver, see [docs/CLEANROOM-HDMI-AUDIO.md](../docs/CLEANROOM-HDMI-AUDIO.md). |
| `malum_hdmi_audio_offset` | `512` | Frames CoreAudio keeps between its writes and the DMA (64 to 3072); by default twice that above 48 kHz and four times above 96 kHz. Raise it if `MalumAudioUnderrunsSteady` counts up; every 48 frames add 1 ms of delay at 48 kHz. |
| `malum_hdmi_audio_test_sad` | `0` | For silent tests only: one short audio descriptor and its speakers, `0x`, the first speaker byte and the three EDID bytes (`0x097f01` = stereo, 32 to 192 kHz, 16 bit; `0x4f0f7f07` = 7.1, 32 to 192 kHz, 16 to 24 bit), added to those of the monitor, so that formats it does not take can be set up. Sound in such a format may be noise. |
| `malum_hdmi_audio_unproven` | `0` | Also offer what the monitor lists but nobody has verified on this hardware: `1` = 20 and 24 bit, `2` = 7.1 at 176.4 and 192 kHz, `3` = both. |
| `malum_hdmi_audio_thr` | `0` | Non-zero: raw value written to the MAI FIFO threshold register instead of the driver default, for tuning on the Pi. |
| `malum_hotplug` | `1` | Polls both HDMI connectors. `0` keeps whatever was connected at boot, `2` reports connected at startup no matter what. Without a monitor, macOS keeps drawing the first display while an add-on (`addon_slot.h`) reads it, at 1920x1080 if none was there at startup, and lets it go 30 s after the add-on stops. |
| `malum_dual_hdmi` | `1` | Publishes independent displays when it can. This also turns on display-directed swaps with one active sink. `0` skips registering the second display. |
| `malum_dual_direct` | `0` | With two displays, `1` draws a picture straight into its display's back buffer instead of copying it there. Not tried with two monitors yet. One display always works that way. |
| `malum_edid_colors` | `0` | `1` tells macOS the colours that the display reports instead of sRGB. On a display with many colours, 8-bit windows then look too strong: the compositor converts only video and RGBA16Float pictures. Without effect where `malum_hdr` offers HDR10: macOS is then told Display P3. |
| `malum_hdr` | `0` | Experimental. `1` offers HDR10 to macOS on a display that shows it. macOS then turns it on by itself, and its own settings can't turn it off. The picture goes out with 8 bits per color, although the standard for these colors asks for 10: gradients can show steps, and a display may refuse it. On a Gigabyte M28U, 60 and 120 Hz are right with 8 and with 10 bits. The desktop's colors look washed out with v0.3.6 and older; with the fixes after it they look right there, and Safari plays HDR video. That the 10 bits arrive isn't proven: `3` sends them, for tests on a display that takes HDR10. `cmdline.txt` wins over the boot-args; there, `2` turns a packed `1` off again. |
| `malum_scanout_buffers` | `3` | How many framebuffers each HDMI display flips between: `2`, `3` or `4`. With `2` a new frame can't start until the display has taken the last flip, which holds the desktop to every other refresh when a frame doesn't fit in what's left of one. With `3` or `4` there is always a free buffer and a flip replaces one the display hasn't taken yet. Each extra buffer costs one framebuffer of memory (about 8 MiB at 1080p); if it can't be allocated, fewer are used. `cmdline.txt` wins over the boot-args. |
| `malum_display_off` | `0` | Brings earlier display behaviour back, to compare both on one image; add the numbers up, `7` is all of it. `4`: WindowServer is not told when its swaps reach the screen (IOMobileFramebuffer frame info), so its timer keeps a phase of its own; `MalumSwapNotices*` in the accelerator's `PerformanceStatistics` counts what it is told. `2`: display sleep only asks the firmware to blank, instead of also emptying the HVS display lists. `1`: the pointer moves only after the desktop frame of its swap was presented, and further swaps of the same client wait for that frame. The `MalumCursor*`, `MalumSubmit*` and `MalumSwapLock*` counters in the accelerator's `PerformanceStatistics` show the difference. `cmdline.txt` wins over the boot-args. |
| `malum_underscan` | Unset | Shrinks the first display's picture inside the HDMI timing, for TVs that cut off the edges: a percent up to 25 (`5`, `2.5`), `h,v` pixels per side or `left,top,right,bottom` pixels. `malum_underscan1` does the same for the second display. See [docs/OVERSCAN.md](../docs/OVERSCAN.md). |
| `malum_underscan_ui` | `1` | Marks every HDMI timing as overscanned so Displays settings always shows the Underscan slider. `0` leaves the flag clear. |
| `pi5_hdmi_probe` | `0` | Logs HDMI hardware state at startup. |
| `pi5_kms` | `1` | `1` lets the kext program BCM2712 HDMI modes itself ([how that engine was written](../docs/CLEANROOM-HDMI.md)). `0` leaves the mode to the firmware. |
| `malum_hb` | `0` | `1` starts the freeze probe: a read-only thread that sleeps 100 ms at a time and logs `[malum:heartbeat]` lines for late timer wakeups (`LATE`), an interrupt pending in the GIC that the CPU doesn't see (`NOIRQ`), a virtual timer more than 20 ms overdue (`TMR`), and an `HB` summary every 60 s. It also publishes the interrupt counters (`MalumInterrupts` on `MalumPi5Status`, layout in `freeze_probe.hpp`) every second. `pi5_hb` is accepted too; `malum_hb=0` wins over `pi5_hb=1`. |
| `pi5_hb` | `0` | Pectin's name for `malum_hb`, accepted as an alias. |
| `malum_trapstat` | `0` | `1` turns on the trap census: every EL0 instruction the EL1 shim rewrites or emulates is counted by instruction class (`RCPC2`, `LDRAA`, `JSCVT`, `PACRET`, ...), by what the shim did with it, by process and, for the emulated ones, by PC. `[malum:trap]` lines report each 10 s interval that had traps (`N` of 2 or more reports every `N` seconds instead), and the totals since boot are the `TrapCensus` property of `MalumPi5Status`. The kernel's EL1 shim has to come from the same tree. |
| `malum_pacrw` | `1` | Whether the EL1 shim may rewrite PAC instructions in libcorecrypto's pages, which it otherwise emulates on every execution. `1` rewrites them only when `fips_mode` has bit `0x4` or `0x40` set, because then `cc_fips_test` never runs the HMAC over that code ([details](../core/kernel/README.md#preserving-the-userspace-corecrypto-self-test-on-26b131)). `0` never rewrites them; `2` always does, for installs whose `cc_fips_test` doesn't run the self-test. The choice is logged once as `[malum:trap] corecrypto pages: ...`. |
| `malum_flagm_patch` | `7` | Trap fast paths, a bit mask. `1` lets the EL0 synchronous vector emulate the FEAT_FlagM instructions Rosetta 2 emits (CFINV, RMIF, SETF8, SETF16, AXFLAG, XAFLAG) and the FJCVTZS and FRINT32Z/32X/64Z/64X traps of JavaScript JITs itself, instead of sending each trap through XNU to the EL1 shim (`core/kernel/flagm_fast.S`); `2` makes the shim replace a FlagM instruction by a NOP the first time it traps when the flags it writes are dead (`core/kernel/flagm_sites.h`, which assumes no flag is passed across a call or return); `4` replaces a FRINT32Z in the code that JavaScriptCore generates in Apple's programs by a SCVTF that does as well there (`core/kext/frint_site.h`, `core/kext/jit_code.cpp`); `7` is all; `0` turns all off. The vector path stays off while `malum_trapstat` is on. Logged once as `[malum:trap] flagm: fast=... nop=... frint=...` and kept in the `TrapShim` property of `MalumPi5Status`. The kernel's EL1 shim has to come from the same tree. |
| `malum_image4_wait` | `0` | `1` lets AppleImage4 wait for the AES engine that the Pi does not have, as before. IOKit then never becomes quiet. Read by the kernelcache patch in `core/kernel/image4_gate.S`, not by the kext. |
| `malum_tlb_pages` | `1` | Read by the EL2 stub, not the kext. The kernel flushes up to 256 pages from the TLB one by one, and larger regions by address space. `0` leaves the kernel as translated: any flush of two or more pages empties the TLB of all four cores. |
| `malum_rosetta_cpu` | `3` | The CPU every x86_64 (Rosetta 2) thread runs on; the EL1 shim binds them all to one CPU so translated code sees x86's memory ordering. A value past the last CPU means the last one (the kext caps it with `ml_get_cpu_count()`), and values above 63 count as 63. Move it off a CPU that services a busy device interrupt. Logged as `[malum:trap] x86_64 threads run on CPU ...` and kept as `RosettaCPU` in the `TrapShim` property of `MalumPi5Status`. |
| `fips_mode` | Unset | corecrypto's own flags, passed on by `cc_fips_test`; the integration boot-args set `4`, which skips the userspace self-test. The kext only reads it for `malum_pacrw`. |
| `malum_devfused` | `0` | At `0`, Malum sets `effective-production-status-ap` in `IODeviceTree:/chosen` to `1`: a Pi 5 is shipping silicon, while the Apple VM device tree says dev-fused prototype, which apps like Geekbench read. `1` keeps the booted value. Geekbench also reads `hw.engineering_sample`; `malum_pack.py` boots XNU with `-engineering_sample_hide_status`, so it reads 0. |
| `pi5_res` | Unset | Optional `WxH` override for the framebuffer resolution, e.g. `1920x1080` or `1280x720`. |
| `malum_dvfs_boost_ms` | `350` | Input/activity DVFS boost duration in milliseconds (`0` to `2000`) when `malum_dvfs` is enabled. |
| `malum_nvme_hmb_mb` | `64` | Caps NVMe Host Memory Buffer allocation in MiB (up to `256`; `0` disables HMB). Alias: `pi5_nvme_hmb_mb`. |
| `malum_nvme_zeromap` | `1` | Enables zero-map DMA for NVMe I/O buffers. `0` disables zero-map DMA. |
| `malum_nvme_vptr_cache` | `1` | Enables virtual-to-physical translation caching for NVMe transfers (`0` disables). |
| `malum_nvme_posted_db` | `1` | Maps NVMe doorbell registers as posted Device-GRE memory (`0` falls back to Device-nGnRnE BAR0). |
| `malum_nvme_fast_barriers` | `1` | Uses lightweight barriers on the NVMe submission/completion fast path (`0` uses full barriers). |
| `malum_nvme_fast_4k` | `1` | Enables the 4 KiB single-page fast path in the NVMe driver (`0` disables). |
| `malum_nvme_dc_ivac` | `2` | Cache-invalidation mode for NVMe reads (`0` to `2`; `2` uses targeted `dc ivac` invalidation). |
| `malum_nvme_mdts_kb` | `1024` | Caps maximum NVMe data transfer size in KiB (`256` to `2048`). |
| `malum_nvme_apst` | `0` | `0` disables NVMe Autonomous Power State Transitions for lower latency; `1` keeps the drive default. |
| `malum_nvme_unmap` | `1` | Enables NVMe Dataset Management (TRIM/UNMAP) support (`0` disables). |
| `malum_nvme_lowqd_spin_us` | `1` | Low-QD foreground read spin window in microseconds (`0` = early-yield only; non-zero enables predictive adaptive spin). |
| `malum_nvme_bg_chunk_kb` | `256` | Enables adaptive NVMe background write chunking with the given chunk size in KiB (`0` disables). |
| `malum_nvme_bg_fg_window` | Default | Foreground activity window size (`1` to `4`) for NVMe adaptive background write chunking. |
| `malum_nvme_fg_reserve` | Default | Hardware I/O slots reserved for foreground traffic (`0` to `15`) during adaptive background chunking. |
| `malum_nvme_fg_grace_us` | Default | Foreground grace window in microseconds before background writes resume full throughput. |
| `malum_nvme_bg_starve_us` | Default | Maximum background write starvation threshold in microseconds (`1000` to `250000`). |
| `malum_nvme_bg_pace_us` | `0` | Base inter-chunk pacing delay in microseconds for NVMe background writes (`0` disables pacing). |
| `malum_nvme_bg_credit_kb` | Default | Background write burst credit in KiB when pacing is enabled (`0`, or `256` to `8192`). |
| `malum_nvme_bg_credit_min_kb` | Default | Minimum background write chunk size in KiB under credit pressure. |
| `malum_nvme_fg_target_us` | Default | Target foreground read latency in microseconds (`100` to `2000`) for adaptive background pacing. |
| `malum_nvme_bg_debt_max_us` | Default | Maximum pacing debt cap in microseconds (`malum_nvme_bg_pace_us` to `2000`). |
| `malum_pcie_aspm` | `0` | `1` allows PCIe Active State Power Management; `0` keeps ASPM disabled for lower NVMe latency. |
| `malum_pcie_mps` | Auto | Overrides PCIe Max Payload Size in bytes (`128`, `256`, or `512`, clamped to common link capability). |
| `malum_pcie_exttag` | `1` | Enables PCIe 8-bit Extended Tag Field when supported by the endpoint (`0` disables). |
| `malum_pcie_mrrs` | Auto | Overrides PCIe Max Read Request Size in bytes (`128` to `4096`, at least `MPS`). |
| `malum_sync_boot` | `0` | `1` forces synchronous driver initialization during boot instead of overlapping independent stages asynchronously. |

> [!WARNING]
> RTC charging needs a compatible rechargeable cell. Check the cell's rated charge voltage first, because the
> firmware maximum can be higher. Never charge a primary cell, and don't use a lithium-ion cell. See the
> [Raspberry Pi RTC guidance](https://www.raspberrypi.com/documentation/computers/raspberry-pi.html#real-time-clock-rtc).

Leaving `malum_rtc_charge` out leaves the firmware setting alone. `ioreg -r -l -n MalumPi5RTC` shows
`RTCChargeMicrovolts`.

`ioreg -r -l -n MalumPi5Status` shows boot results and watchdog samples. `ThrottleFlags` is the raw firmware
word, with history in bits 16–19. `ThrottleStickyFlags` keeps the four conditions in bits 0–3 for the rest of
the boot: under-voltage, ARM capping, throttling and the soft temperature limit, in that order. A zero validity
flag means the last read failed.

## Building

```bash
python3 core/kext/build_malum_kext.py \
  --kc-ref /path/to/vma2_arm64.img \
  --kc-in  /path/to/vma2_arm64_e.img \
  --kc-out /path/to/vma2_arm64_e.img
```

## MT6893

macOS starts from a running Linux with kexec, or without Linux from a first stage ([boot](../boards/experimental/retroid-pocket-4-pro/boot/README.md)).
"On the device" always means my one Retroid Pocket 4 Pro. Build on the output of `inject_el1_shim.py`, then run
`boards/experimental/retroid-pocket-4-pro/boot/el1_only.py` on the result:

```sh
python3 boards/experimental/retroid-pocket-4-pro/kext/build_mt6893_kext.py --kc-ref build/work/vma2_arm64.img \
    --kc-in build/work/vma2_mt.img --kc-out build/work/vma2_mt_kext.img
python3 -m unittest tests.test_mt6893_kext tests.test_mt6893_safety tests.test_mt6893_ufs   # encodings, and the drivers against models
```

`pack.py` adds the device tree node `/arm-io/mt6893-msdc1` for the handheld only. Without it, as in QEMU, the driver stays off and
touches no register. The kext leaves the first 16 KiB of its RW region to the ring of `el1_only.py --trace`.

The microSD driver works on the device: 4-bit High Speed at 48 MHz, 23 MB/s for reads, or DDR50, 44 MB/s for reads and 16 MB/s for writes. A test version also ran SDR104 at 192 MHz: up to 87 MB/s
for reads and 35 MB/s for writes, and its write test passed. Checksums of
ranges from the first to the last block match Linux's, and macOS finds the card's partitions. The write test has passed three times, once in DDR50, and Linux
found nothing changed outside its window in the parts of the card that were compared. macOS's desktop has run from the nested disk on the device.

macOS shares the card with Linux. It gets one partition of the card, of type `E6A24632-D35E-4B1C-AB80-D920F695FDF8`, which holds a complete
disk of its own: a GPT and APFS containers, in 4096-byte blocks. The driver shows macOS this nested disk and nothing else, so whatever
macOS does to "its" disk, partition table included, stays inside the partition. Every write command is checked against the partition
once more on the controller's registers. macOS gets no disk, and the log says why, unless both GPTs of the card are valid and agree,
the partition has this type, starts on a 4 MiB boundary, and the nested disk fits into it.
A write completes only after the card has stored it, and is tried three times. If it still fails, this one request returns an I/O
error and later writes go on. Writes end for good, until the next start, only when the card does not come back to its ready
state or the DMA cannot be stopped. `malum_sd_write` together with `malum_sd_power=0` is refused.
A reset can therefore only lose or tear requests that had not completed.

An orderly Linux shutdown, which kexec runs, switches off the card's supplies and stops its clocks. The driver
disables the I2C5 interrupt in the GIC (`mt6893_i2c.cpp`) and sets up the MSDC1, I2C5 and AP DMA clock gates, the MSDC1 clock source (MSDCPLL / 2, as in Linux; the PLL is started if Linux has stopped it), the MT6360's LDO3 (3.3 V, or 1.8 V for DDR50) and
LDO5 (on/off only), every MSDC1 register it depends on, and the card itself. It relies on Linux for MAINPLL, MSDCPLL's multiplier, the I2C5 clock source
and bus timing, the function, pulls and drive strength of GPIO51 to 56 and the I2C5 pins, and LDO5's voltage.

### Gamepad, touchscreen and volume keys

The built-in gamepad is a mouse and a keyboard. On the device all buttons, the D-pad and both sticks arrive, 125 reports a
second and none damaged. In the desktop the pointer, scrolling and the clicks work. `pack.py` adds the node `/arm-io/mt6893-pad` for the handheld.

| Control | macOS |
|---|---|
| Left stick, right stick | Pointer, scrolling |
| R1 or R2, L1 or L2 | Left click, right click |
| D-pad | Arrow keys |
| A, B, X, Y | Return, Escape, Space, Tab |
| Select, Start (held) | Shift, Command |

The table is `kControls` in `mt6893_pad_proto.hpp`. Directions are right for the device in landscape, A/B/X/Y on the right, if the
picture is upright that way, whether a display driver or macOS turned it. `malum_rotate=90` is for the panel's own
portrait picture. `malum_pad=1` turns the driver on. `malum_pad_log=1` prints what is pressed, for tests; otherwise no input is logged.
`malum_input_guide=1` leads through a test of a USB keyboard and the pad in large letters on the panel, and logs the result;
`malum_input_guide=2` does the same for the volume keys, the touchscreen and the pad's directions.
The drivers that it tests must be turned on as well. To play them to macOS in QEMU, pack with `--target qemu --pad-test` and see `tests/mt6893_pad_feed.py`.

The touchscreen, a Hynitron CST3xx on I2C0, is a pointer for one finger and a trackpad for more. Both work on the device. A tap clicks,
moving the finger drags, resting it for 0.6 s is a secondary click. A tap within 0.4 s and 5.8 mm of the last one
clicks at the same place, because macOS counts no double click otherwise. The driver polls: it looks at the chip's signal every 8 ms
and uses the bus only if there is one, while a finger is down, and ten times a second. It resets the chip and sends it nothing but
the few commands of `write_allowed()` in `mt6893_touch_proto.hpp`. The chip's supply, 2.8 V from the MT6360, is switched on if it is off or
too low, and the bus gets its timing and pins if nobody has set them. Linux does both, so after Linux neither happens.

Two to five fingers are a trackpad: a second HID device, to which macOS attaches its own driver for built-in trackpads. The driver
sends it the fingers' places, 0.01 mm being the unit, and the window server makes scrolling with momentum, pinching, turning and swipes of
them, as System Settings has them. The mouse and the trackpad are never used at once: when a second finger lands, the pointer goes between the
fingers, no button is pressed, and one finger counts again only when all are up. Two fingers that are lifted within 0.25 s without
having moved are a secondary click, sent by the mouse. Fingers that land during a drag change nothing (`mt6893_trackpad_proto.hpp`).

`malum_touch=1` turns the touchscreen on, as a mouse with absolute positions and the trackpad; `2` is the mouse alone. `3` makes it a digitizer, for experiments: in the desktop in
QEMU taps did not click then, and the pointer disappeared. `malum_rotate` is shared with the pad,
`malum_touch_log=1` prints touches, how many frames a second the chip sends for several fingers, and a line for each gesture that the trackpad sent.

`mt6893_backlight.cpp` drives the display PWM on GPIO40. This macOS is the one for virtual machines, and for their displays it has a
brightness control that needs no device: a service named `AppleParavirtDisplay` with a table of the lowest and highest level, and
then every picture for WindowServer's framebuffer (`mt6893_iomfb.cpp`) says how bright it is to be, in nits. That gives the slider in
System Settings and Control Center and the brightness keys of keyboards; macOS keeps the level over a restart. In a virtual machine
macOS would leave all of that to the host, so `mt6893_vmm.cpp` tells `corebrightnessd`, and only it, that this is none. The panel
was never measured: the scale is chosen so that macOS's first 150 nits are level 60 of 255, which the loader leaves. While the
display sleeps, and only then, the backlight is off.

The volume keys are a consumer control device, polled on the keypad block (`malum_buttons=1` turns them on, `malum_buttons_log=1` prints them). The power
key is behind the power chip, whose status register is read every 40 ms with `malum_power_key=1` or `2` (`mt6893_power_key.cpp`).
It is off by default. With `1` it has woken the screen on the device; `2` has not been tried there.

### MT6893 display

macOS sees one landscape mode, 1334x750 at 60 Hz. Linux has set up panel, clocks and data path; the driver only moves what the overlays read.

| File | Contents |
|---|---|
| `mt6893_display_proto.hpp` | Geometry, damage, swap record, page flips and pointer layer. No kernel calls: `tests/mt6893_display_test.cpp` runs it against a register model. |
| `mt6893_display.cpp` | Has the Mali turn each picture into the hidden one of two panel buffers and flips after RDMA0's frame-end interrupt. Without a GPU it compares with the last picture and turns what differs itself. The pointer is a layer of its own, so moving it draws nothing. |
| `mt6893_turn.hpp`, `mt6893_turn_shader.h` | The Mali's job for that: a compute shader of a few dozen instructions, sent by `turn()` in `mt6893_gpu_client.cpp`. `tests/g77/turn_shader.c` makes the machine code, `drivers/experimental/mali-g77/metal/build.sh turn` compares it with its source and runs the job on the software GPU. |
| `mt6893_iomfb.cpp` | The IOMobileFramebuffer service and its user client. Apple's class sizes and field places come from the kernel at build time (`kernel_layout.py`). |
| `mt6893_accel.cpp` | The accelerator service that makes WindowServer load `MalumCpuMetal.bundle` (`drivers/experimental/mali-g77/metal/build_cpu_metal.py`), which draws on the CPU. |
| `mt6893_clock_identity.cpp` | Without an Ethernet interface macOS has no clock identity, and WindowServer waits for one at its start. 15 seconds after the kext has started, this makes one up if there is still none. |
| `mt6893_display_check.cpp` | `malum_display_test`. |

If the overlays are not running as expected, the driver stays off and the text console stays on. While a desktop is shown, console text, panics too,
goes to the other buffer and cannot be seen; the RAM log still has it. In QEMU the registers are a page of RAM and frames end by a timer.

### MT6893 GPU

The kernel's part is in `drivers/experimental/mali-g77/`: `g77_jm.cpp` runs the hardware, `g77_service.cpp` keeps the programs' memory and jobs apart.
The code for the Mali's two job slots used to follow Linux's panfrost step by step. I had it written anew, from a fact sheet about the
hardware and without that driver or the old code at hand. It has run on the device in four starts, with page faults, hangs and ten GPU
resets made on purpose (`tests/g77/trouble.m`), and is as fast as before.

## Fan, temperature, battery and power off

Seen on the device: all sensors, the battery's readings, the fan at all speeds and the amplifiers switched off. With
simulated faults also: the power off of a chip that is too hot, the one without working sensors, the forced one when the stop hangs, and the watchdog's reset
when the thread stops. No real fault has caused any of them, and the rule for 112 C came later. The other rows of the table ran only in host tests and QEMU. `mt6893_safety.cpp` starts before everything else and
watches once a second, four times a second when it is hot. `mt6893_safety_policy.hpp` has the rules, without hardware:

| What happens | What it does |
|---|---|
| Nothing special | Fan from the hotter of two curves: board 30 % up to 42 C and 100 % from 46 C, chip 30 % up to 65 C and 100 % from 85 C. Up at once, down in steps |
| A temperature sensor gives nothing for 3 s, or the same value for 20 s | Fan at full speed until it has been back for 10 readings |
| The calibration from Linux is missing, damaged, or does not fit | Fan at full speed. The chip counts as hot as it can be with any calibration, up to 30 C more than it is |
| Chip at 105 C twice in a row, or silent after 95 C | Orderly stop, power cut after 15 s at the latest |
| Board at 70 C, or at 60 C without the chip's sensors | Orderly stop, 45 s |
| No temperature at all for 2 minutes, no battery voltage for 5 minutes | Orderly stop, 60 s |
| Battery below 3.45 V on average over 10 s and not charging | Orderly stop, 45 s |
| Battery below 3.30 V three times in a row | Orderly stop, 15 s |
| Battery at 4.42 V, or at 4.36 V while the second charger is on | Orderly stop, 60 s. With a cable, Linux then starts and takes charge of it |
| The thread itself stops | The watchdog is no longer restarted after a minute, and resets the device into Linux 31 s later |

An orderly stop is XNU's own `reboot_kernel()`: programs end, the file systems are unmounted. Then `mt6893_shutdown.cpp` stops the
drivers, the amplifiers first, and PSCI switches off. The amplifiers do not wait for that: every power off by the safety layer
switches them off at once, and only the next boot can switch them on again. The same function runs in front of every other halt and
restart. A driver with DMA of its own adds its stop function to `stop_devices()`. With a cable plugged in, the power chip starts
the device again.

A render job can name 512 buffers instead of 64, if the plug-in asks for it. And `IOSurfaceLock` waits for the jobs that use the surface, as
with Apple's drivers: `mt6893_gpu_client.cpp` takes the place of the first instruction of `IOSurface::lockSurface`. The plug-in relies on
that. It calls a command buffer scheduled as soon as the kernel has its jobs, and runs the scheduled handlers then, so a browser goes on with
the next picture while the GPU draws. Command buffers that present a drawable keep the old way, as do kernels without the lock.
`tests/g77/surface_lock.m`, `scheduled.m` and `handler_order.m` test it, on a Mac's own GPU too, to compare. All three have passed on
the device (each of the lock's eight cases 1500 times, with every pixel right).

Mipmaps and cube maps are read by the Mali's texture unit. Array and 3D textures still go through memory reads in the shader, which is slow.

### Without Linux

Linux used to set up a lot before macOS started. After a start from the bootloader the drivers do that themselves, and after Linux they leave it alone. This is
what has run on the device since December 29, and what hasn't:

| Part | What the driver does | On the device |
|---|---|---|
| Sensors and fan | sets the sensors up with the chip's fuse values | works |
| CPU | starts the clock firmware, with voltages that this chip's fuses allow, or the chip maker's standard ones, 1050 mV at most | works, up to 2.0 and 2.6 GHz. With the chip's own voltages (`mt6893_voltage.hpp`) and all cores busy it held 1525 MHz (A55), 1985 and 2127 MHz (A78) after two minutes, with the chip at 75 to 80 C, and 1350, 1740 and 1938 MHz after five. An earlier start held 1800, 1985 and 2032 MHz after two minutes, at 72 to 75 C; why it was more is not known. The standard voltages gave 1625, 1624 and 1745 MHz after two minutes, on another day. Results were compared: five minutes on all cores, about ten minutes of `malum_load_plan=4`, and at 2600 MHz about two minutes for each of the two A78 groups, none wrong. All of that on one device. Not checked: hours at the top clock, a chip below 18 C, another device |
| Internal storage | always starts the link anew | works |
| USB | resets the controllers, sets up the port | hub, keyboard and mouse work |
| Touchscreen | sets up its bus, switches its supply on | works. The fix for a supply left in its low-power mode hasn't been tried there |
| Charging | wakes the USB-C port controller, takes our own resistor as the sign of a supply | works |
| Second charger | switches it off, since it would charge further than this battery should be | not seen: it was already off |
| Sound | switches the audio block's power on if it is off | sound works. Not seen: that the block was off before |
| 5 V for a USB device without a supply | see [USB](#usb) | **doesn't work yet**, only run against a model |

A start without Linux, from the first bootloader, has no record from Linux, and nobody has set up the sensors. `loader.c` then passes the
fuse values from the bootloader's device tree (`boards/experimental/retroid-pocket-4-pro/boot/fuses.h`), and the kext sets the sensors up itself (`mt6893_sensor_start.hpp`) and
compares each with the board's sensor. The fan starts at full speed and slows down once the sensors are trusted. If the
values are missing or damaged, it stays at full speed and only the board's sensor watches. The I2C buses get their timing from
`set_up_buses()`. The drivers ask `mt6893_safety::without_linux()` whether to do what Linux else has done; `malum_no_linux=1` has them do it
after Linux too, for tests.

There is no sensor in the battery. How much the main charger takes from the USB-C port stays as Linux or the bootloader left it
(1.5 A or 0.5 A), unless `malum_charge=2` or `3` lets `mt6893_charge.cpp` raise it to what the supply can hold: 1.5 A at most with `2`, 2.5 A
with `3` from a source that offers 3 A. If the voltage falls to the charger's floor, the limit goes back until it is just above, and stays. It goes
back to 0.5 A when the supply goes, when the board or the chip is hot, when readings are missing, and before every stop.
While the port gives power nothing is written, and the charge voltage never is. The second
charger is switched off if it is on, as the bootloader leaves it, and then stays off. After a start from Linux the limit that it found is the most,
until the supply has been unplugged once.

`malum_pd=1`, only with `malum_charge=3`, speaks USB Power Delivery (`mt6893_pd.cpp`): 9 V at 2 A at most from a supply that has
them, else its 5 V with the current that it names. It is off by default. `mt6893_pd_proto.hpp` holds the decisions and the list of
messages that may be sent. After a start without Linux a supply that is already plugged in has stopped asking, so the port opens its
pins for a second, which is an unplugged cable for the supply: the voltage goes away and comes back, and with it a hub's devices.
On the device it got 9 V from one 60 W charger behind one hub, also after replugging. With eight busy cores the battery then gained 0.4 A instead of losing 0.1 A.
Not tried: another charger, a charger without the hub, a battery that is far from full, and what the bootloader does if macOS crashes while 9 V are agreed. `mt6893_i2c.hpp` and `mt6893_pmic.hpp` list
everything that may be written over I2C and to the power chip, and are the only way to these buses: open a `Session`, which holds
the bus until it ends. The speaker amplifiers are switched off at the start and read back.

### USB

The USB-C port works as a USB 2.0 host with Apple's `AppleUSBXHCIPCI`, which finds the controller behind an emulated PCIe
bridge, as in the [Apple USB stack](../docs/APPLE-USB-STACK.md) of the Pi 5. On the device a high-speed hub and a full-speed
keyboard and mouse behind it work. Not tried: USB disks and isochronous devices. The kext puts the port in the host role. Its 5 V stay as Linux left them: on if a device was attached. With
`malum_usb_5v=1`, `mt6893_port_power.cpp` switches them on for a device without a supply: only if the port had no voltage for two
seconds and one CC pin shows a device's resistor. They go off within a quarter of a second when that is gone, and at every stop. After five failures in a row, or ten in all, they stay off until the next start. The charger's own watchdog runs meanwhile, for a panic or a hang; whether it really switches them off has not been tried. A cable or hub that
gives power is never fed. **Don't plug a charger into a hub that the device feeds: the driver can't tell.** All of this has only run against a
model, so it is off by default. After a start without Linux it also resets both controllers, switches on what supplies of the PHY are off,
and gives the PHY Linux's settings (`mt6893_usb_phy.hpp`); that works on the device. After Linux it only counts what differs, which
should be nothing.

- This controller needs a schedule for every interrupt and isochronous endpoint, in two reserved words of the endpoint
  context. Apple's driver leaves them 0. The kext fills them in; without them the keyboard enumerates, but none of its
  reports arrives.
- The controller does not see the CPU's caches. Input buffers that share a cache line with other data are replaced by a page of
  their own for the transfer; a keyboard's reports are such a case.
- The kernel's USB HID drivers wait until user space can say whether it has a driver of its own. The restore environment
  never does. `--early-usb-hid` ends that wait.

**Audio** is an `IOAudioFamily` device with two engines, "Speakers" (stereo) and "Microphone" (mono), 48 kHz and 24 bits. With
`malum_audio_sim=1` it runs on a simulation: the position follows the system clock, output ends in memory, and the microphone
hears a 480 Hz sine at -20 dBFS. `malum_audio=1` is the real way to the speakers, the headphones and the built-in microphone. Without either
argument there is no audio device. `malum-audio/probe/mt6893_audio_check.c` checks both directions through CoreAudio inside macOS.

**On the device headphones have played a test tone, measured in the chip and heard, and the microphone has recorded speech. The speakers have played the hands-on test, heard and measured with the microphone.** The way to the speakers is: ring in memory, DL1 of the
audio front end, its digital gain, the MT6359's codec and headphone buffer (`mt6359_playback.hpp`), two AW87390 amplifiers on I2C7.
The amplifiers do not protect the speakers, and at this path's usual settings they rattle. So there are several limits, one behind the other:

- samples: at most the volume's own gain, also for a mix above full scale. The speakers and the headphones each keep their own position of the
  volume control (`Volumes` in `mt6893_audio_policy.hpp`), and the slider moves when a plug goes in or out. The speakers have a louder curve of their
  own, the headphones start at -37.4 dB. What may have been meant for the speakers never becomes the headphones' level: louder counts for the headphones only while
  they play and have been heard for 2 s, so not while nothing plays, since the plug is only watched during a stream. The slider then
  goes back when the sound starts. After a change nothing is heard until new samples have come and what the ring held before has been played
  (0.4 s), and then the sound rises from silence. The speakers take no more than -10.3 dB until they have been heard. The chip's own peaks are compared with the gain 100 times a second, 5 % more ends the sound. Every start fades in over 50 ms. For the speakers nothing passes below 300 Hz, and a loud sound that lasts is turned down;
- the front end's monitors, read 100 times a second: if they show more than the limit, the sound ends. `ioreg -r -c MalumMT6893AudioEngine` has their peaks since the last second
  (`MalumAudioChipLeft`, `Right`, `Out`; 8388608 would be full scale) and the plug (`MalumAudioPlug`: 1 plugged in);
- the front end's gain field and the headphone buffer. They also hold when the CPU no longer runs. Together they are the loudest there is:
  -3.3 dB for the speakers (63311 and -3 dB), -28.3 dB for headphones (8000 and -10 dB), or with `malum_audio_loud=1` -1.3 dB, stock Android's (63311
  and -1 dB). For headphones the buffer goes above -10 dB only while the amplifiers are locked off, and they are free again only after it has been read back as
  low (`mt6893_pmic::end_loud_headphones()`); with `malum_audio_jack=3` they are locked until the next boot. On this handheld the speakers were "not
  very loud" at -16 dB. At -3.3 dB they sounded loud and clean in a listening test, up to the top of the slider, and I have used that level in Linux for hours. At
  Android's +3.7 dB they rattle. Not in the hands-on tests;
- the amplifiers' own settings. They are the vendor's data and not in this repository: `pack.py --speaker-tuning FILE` takes them from a private
  file, and only the one with the known hash counts, in `pack.py` and in the kext;
- the amplifiers are the last thing that goes on, after everything before them has been read back, and the first that goes off. Any
  error switches them off until the next start. They need the safety layer (`malum_safety=1`), which must have confirmed them off once.
  At an emergency power off and at every halt it switches them off first and locks them until the next boot.

What has been played is cleared from the ring. After a panic the hardware still goes on, and would repeat the last 100 ms or so in every
round until the watchdog resets, half a minute or more: at its start a panic sets the gain field to 0 (`malum_mt6893_halt_restart_hook`).
**If the kernel hangs without a panic, nothing does that**, and the stutter lasts until the reset, at the level of the limits above.
All gains add up (`tenths_at_amplifiers()`): the first speakers' test had 8000 twice, -46.6 dB, and nobody heard it.

`mt6359_playback.hpp` cannot even name a gain of the headphone buffer above -1 dB, reads the gain back before every step, moves it by 1 dB at a
time, and mutes it with its very first write. A step that fails mutes the buffer and takes its power away. `mt6893_pmic.hpp` stands behind it with
a list of what each field of the codec may be written with, and refuses every louder gain without the two permissions above.

The headphones hang on the same buffer as the speakers' amplifiers, and nothing in the hardware switches between them. The driver sets up the
MT6359's plug detection (`mt6359_plug.hpp`) and looks at it at every tick, 100 times a second, while it plays. Plugged, unclear or unreadable:
the amplifiers go off at once, and the sound comes back from 0, with the low tones that the speakers do not get. They go on again
when the jack has been empty for half a second. If they do not go off, everything does. After ten changes in a
short time they stay off until the next start. The detection is read back at every start, and counts as unclear if it is not as it was set up. On the handheld the chip
kept its first answer, "plugged", through five plugs pulled out, while two other bits of the same register followed the contact. So only what both say counts as empty. If
they differ, or a register of the set-up has changed, the driver sets the detection up again, six times at most; until then the speakers stay off.
To acknowledge the change alone is not enough: on the handheld the chip then said "empty" and missed the next two plugs, until a new set-up. The one
sign of that is a change that waits in 0x26AC, so with one waiting, "empty" does not count either. Each start of a stream that may use the speakers begins with
a new set-up, which takes 0.3 s. Whether the detection then sees every plug by itself has not been shown on the handheld yet.
The microphone and the buttons of a headset do not work.

The microphone (`mt6893_microphone.hpp`) is on, with its supply, only while a program records. At the start of the kext the two lanes between the
power chip and the front end are measured, before anything can play: a test pattern at each of the 43 phases of the sender's clock, once with the
receiver's plain clock and once with the inverted one that recording uses. The log has both pictures. Recording uses phase 0 on both lanes unless
`malum_audio_phases=1` asks for the phases farthest from a change, which counts only if the two pictures differ. The recording gets 12 dB more in software, and its first 100 ms are silent.
Playing and recording share clocks, the converter and the codec's digital part (`mt6893_audio_front.hpp`), which stay on as long as one of them runs.

**The hands-on test.** `malum_audio_test=N` plays through the driver without CoreAudio, so the small restore environment is enough. It starts 45 seconds
after the kernel, says in large letters what to do, logs `AUDIO TEST` lines with a verdict for each step, and restarts the machine at the end.
`1`: silence for a minute, then plugging and unplugging five times. `2`: the same after a start with a plug in. `3`: tones for headphones, first not on the ears.
`4`: tones for the speakers, plugging while they play, and the stop of a halt. `5`: the microphone. `6`: a tone for headphones during which the test hangs on purpose:
a second thread must silence it after a second, as it would in 3 and 4. `7` and `8` are for a device in the hand: `7` has the tones for headphones, the hang, and at the end, when no sound
can come any more, three rounds of plugging, `8` the speakers, quiet and then at the normal limit. They go on to the next part only if everything
before was right and the user says "clean" with the plug. In `1` to `3`, `6` and `7` a plug that is not seen for 6 s gets a new set-up of the detection; in the
rounds at the end of `7` only after 14 s, and the step then counts as failed. Use `malum_audio_jack=2` with 1 to 3, 6 and 7, so that the speakers stay off
whatever the detection says, and `malum_audio_cap=2000` with 3, 6, 7 and the first run of 4. The tones are 480 Hz, at most `malum_audio_cap`, and pass the limits above.
`8`, the speakers, wants `malum_audio_cap=65536`. All gains add up at the amplifiers' input: samples at 8000 and the gain field at 8000, too, were -46.6 dB,
which nobody hears. So here the samples go to full scale and the gain field alone is the wall: -34, -28 and -22 dB, and only after the user has said "clean" with the
plug -16 dB, never more (`kTestWalls`). The microphone measures how strong the tone arrives (`AUDIO TEST MICROPHONE`, no sound is kept), and the log has the amplifiers' registers:
these are the vendor's values, so such a log is private.
`9` asks one question: is anything heard? With `malum_audio_jack=2 malum_audio_cap=8000` a tone comes for 20 s each at a quarter of the limit, half and all of it, and who
hears it pulls the plug out; then left, right and both, no louder than that. During every tone except the short beeps the test compares the peak at the front end's monitors, before and
after the gain, with what it should be, and sees whether samples arrive in the codec. A tone without this proof is not ok; one that is louder ends the sound and the run. That
watch begins before the gain goes up: once round the silent ring first, then at every turn. Nothing in
the chip shows what comes out of the jack. During the first tone it also logs every register of the path beside the value that Linux had, and at the end of `9` it measures the other word setting.
`mt6893_audio_steps.hpp` has the steps.

**The timer.** CoreAudio, AudioToolbox and seven more of Apple's audio libraries are built for a 24 MHz timer, as in all of Apple's machines, and do not
ask how fast it is. At the 13 MHz of the device they skip ahead several times a second. `malum_clock24=1` gives them the real
frequency (`mt6893_clock24.cpp`): the kernel checks the hash of each page of the shared cache after reading it, and right after that check
the kext replaces the doubles 24000000.0 and 1/24000000.0 in nine pages, in memory only. The files and their signatures stay as
they are. A page is only touched if its place and its whole content are those of macOS 27.3.1 (26C91); `find_clock_constants.py` makes the table
for another version. Tried in QEMU with the simulated device: at 13 MHz recordings of 2 seconds had 4 to 10 gaps without it, and 0 to 2 with it.
The same option corrects the instructions in those libraries, in AudioSession and CoreMIDI, and in `audiomxd` and `systemsoundserverd`
that have the ratio 125/3 or times in ticks (1 s, 100 ms, and 50 us and 50 ms as limits of real-time threads) as numbers: 119 places in 58 pages, listed in `mt6893_clock24_code.hpp`, which `find_clock_code.py`
writes. Among them is where CoreAudio's thread waits for its next buffer. At 13 MHz such a time is 1.85 times too short in nanoseconds
without it. Not covered: AudioServerDriverTransports_IOA2, the checks of Audio Units, MediaToolbox, haptics of game controllers and external display
synchronisation. The kernel's limits for real-time threads are widened too, by the audio driver, because
CoreAudio asks for 1200 to 1,200,000 ticks of computing time.

Swift has the same mistake in its code: `Task.sleep` and `Clock.sleep` (libswift_Concurrency, `swift_dispatchEnqueueWithDeadline`) turn a
deadline, counted from the start of the system, into ticks as nanoseconds * 3 / 125. At 13 MHz a sleep ends when 24/13 of that time has
passed, so ten minutes after the start one of a second lasts more than eight minutes. At QEMU's 62.5 MHz it ends at once, and `homed` keeps
a core busy with it. `malum_clock24=1` replaces the calculation in that one page, too. In QEMU at 13 MHz, 7 and 11 minutes after the start, a sleep of 2 s took 2.1 s with it; without
it, it was not back after 20 s. Dispatch itself and the kernel's timers ask for the
real frequency.

**objc_msgSend.** It reads an entry of a class's method cache, function and selector, with one LDP while another core may write it with one
STP. Apple's chips do both in one piece (FEAT_LSE2); the Cortex-A55 and A78 do not promise it. The new selector with the old function, 0,
means a jump to address 0. At the same place as for the timer, the kext changes one instruction in each of the four lookups of a
message-send page, in memory only (`mt6893_objc_cache.hpp`): function 0 counts as a miss, and the slow path finds the method under the runtime's lock.
On by itself on cores with neither FEAT_LSE2 nor pointer authentication; it recognizes the code and not the version of macOS.
`tests/mt6893_pair_tear.c` counts torn accesses in Linux, `tests/mt6893_objc_tear.m` jumps to 0 in macOS.

Give `pack.py` the `usb.json` from the build directory with `--usb`, or USB stays off.

The Wi-Fi driver runs on the device, at 2.4 and 5 GHz. Switched off and on in macOS, it was back in its network by itself after 1 to 2 s (three times in
one run, off for 10, 10 and 60 s). Not tried: longer off, system sleep, another access point, a network that stays away. `--wifi` builds it into the kext and `malum_wifi=1` turns
it on; the image needs `--radio-files`. It starts the radio from nothing, then scans and joins open, WPA2 and WPA3 networks with
802.11n and ac, up to 80 MHz and two streams. Not there: 802.11ax, 160 MHz, LDPC, power saving, roaming, noise level, interrupts (it polls). Transmit
power is limited to 16 dBm or less (`mt6893_wifi_country.hpp`).

The Bluetooth driver works on the device for sound, with Wi-Fi in use. Calls, keyboards and gamepads are not tested. `--bluetooth` builds it and the port `/dev/cu.BLTH` into the kext, `malum_bluetooth=1` turns it on, and the
image needs `--radio-files`. `mt6893_bluetooth.hpp` starts the firmware, `mt6893_btif.hpp` is the serial link to it, polled; Wi-Fi and Bluetooth share the
power code and work together in one kext (`--wifi --bluetooth`). Wi-Fi starts first,
so that a Bluetooth that fails finds it running and leaves it alone; one that dies three times in a row is given up until the next start. macOS encodes the sound
for a speaker itself: every vendor command, and so every offload, is answered with "unknown command". Twice a minute while data flows the log
has a `[MALUM-BT] data` line: buffers of the chip in use, the longest wait for it and the longest gap in what macOS sent. No address, no name. The chip's list of commands
lacks three settings that macOS insists on at the start (0x0C2C, 0x0C3C, 0x0C5B): `name_settings()` in `bt_packets.hpp` adds them, `settle_refusal()` answers for them.

`--sim-wifi` builds macOS's side of the Pi 5's driver into the kext, with a radio that is made up
(`wifi_sim_*`): open, WPA2, WPA3 and hidden networks, and some that fail on purpose. Their password is `malum-simulated`, and the host
behind them, 10.77.0.1, answers ARP, ping and DHCP. `mt6893_wifi_mac.hpp` lists what the driver for the real radio has to do.

The UFS driver (`ufs_core.hpp`, `mt6893_ufs.cpp`) has read the device's unit on the link that Linux left and on one it started itself, and passed one short write test (19 MiB) in `userdata`. The full macOS 27.3.1 runs from it on the device
and writes to it. It is off unless `malum_ufs=1`. The internal storage also holds the machine's firmware, so:

- `build_mt6893_kext.py` builds it read-only: `ufs_guard.hpp` then lets nothing pass but reads, and no boot-arg changes that. Only
  `--ufs-writes`, for QEMU, builds a driver that can write, and `pack.py` refuses to put it into a device image.
  The rest of this list describes that build. A third one can start the link, but not write; see below.
- `--ufs-userdata` builds the only driver that can write and may go to the device, and `pack.py` takes it only with its own
  `--ufs-userdata`. It writes to one partition of one known unit, Android's `userdata`, whose place is fixed in `ufs_userdata.hpp`: the
  partition keeps its type there, because the unit's table must not change. The numbers are checked twice, against the table when the
  driver starts, and for each request before the doorbell. A unit with any other table gets no disk. The last blocks of the
  partition, less than 4 MiB, stay unused. It writes nothing without `malum_ufs_write`, and that partition's old content is lost.
- Without another argument macOS sees the whole data unit, read-only. `malum_ufs_read` and `malum_ufs_write` show it only the disk nested
  in one partition, with the rules of the microSD driver above: same partition type, both GPTs valid and equal. No partition of
  a stock device has this type, so writing cannot be turned on by a boot-arg alone.
- `ufs_guard.hpp` is a list of what may be sent. It checks each request as it lies in memory for the controller, in the one
  function that rings the doorbell. The only command that stores data is WRITE(10), to the one data unit and inside the
  partition. Everything that is not on the list is refused: unmap, format, write buffer, mode select, descriptor and attribute writes, RPMB, boot
  units, and every flag but fDeviceInit during a cold start.
- The device has a write cache. If it, or the controller, is reset while written data has not been flushed, all later writes and
  flushes fail, so that macOS cannot go on as if the data were safe.
- The controller does not see the CPU's caches. Its lists are uncached. It reads and writes the caller's buffer directly if that consists
  of whole cache lines, else a bounce buffer.

On the device the driver continues on the link that Linux left (gear, lanes, clocks, PHY). A normal kexec does not leave one: Linux
powers the device down and stops the clocks, the driver sees that and stays off. Linux has to be told to keep it, with a small
module that calls `ufshcd_hold()` once, which ends clock gating, and removes the `shutdown` hook of the SCSI driver
`ufs_device_wlun`. The loader then waits for Linux's last requests before it copies the kernel, and turns the controller off if one does
not end. The read-only build cannot start the link, so a fatal error ends the disk: all requests fail from then on.

With `--ufs-link-start` (or `--ufs-userdata`, `--ufs-writes`) and `malum_ufs_cold=1` the driver starts the MT6893's link itself (`mt6893_flashlink.hpp`), when Linux left none,
after a fatal error or a lost link, and always after the first bootloader, whose link's gear is not known. It opens the clocks, gives the M-PHY's signals back to the hardware, resets device and host, starts the link and changes to
high-speed gear 4 with two lanes. If a gear does not work it tries again with half of it, down to the slow mode of the link's startup.
Open requests are then sent again, but after four restarts the driver gives up: every restart resets the device. If the link fails twice at
one gear, the next restart uses half of it. If written data had not been flushed, it is lost, and all later writes fail. `mt6893_flashlink.hpp` is written from a fact sheet alone
and has **not run on the device yet**; the code before it has, in the slow mode and in gear 4 with two lanes, each time at the first attempt. The restarts after an error have only run against a model in the host tests, with both. What the registers hold as they were left, before each reset, and with the link, is in the log. The `--ufs-link-start` build still cannot write data, flush the cache or change a
setting: beyond reads its guard passes only the link commands and `fDeviceInit`, both only during a cold start. `pack.py` puts it into a
device image only with its own `--ufs-link-start`.

At a halt or restart the driver takes no new requests, waits up to 4 seconds for the open ones, has the device store its write cache (only if
macOS may write) and stops the lists.

`pack.py --target qemu-ufs` is for QEMU's `-device ufs`. `boards/experimental/retroid-pocket-4-pro/boot/ufs_test_disk.py` makes a disk for it, with `--userdata` one with the size and
table of the device's unit, and checks that nothing outside macOS's partition changed, `ufs_power_cut.py` makes from a log of QEMU's writes the disk that a power cut would leave.

| Boot-arg | Default | What it does |
|---|---|---|
| `malum_connsys` | off | Test of the radio subsystem as Linux leaves it over kexec. `1` reads its state, `2` also stops its DMA, `3` also asks the running Wi-Fi firmware what it can do, `4` also listens for networks. It never sends on the air. `5` switches it off and starts it from nothing, `malum_connsys_rounds` times (default 1), and listens. `6` does the same with Bluetooth and asks for its version; it sends nothing on the air. `5` and `6` need an image with `pack.py --radio-files DIR`: the device's own firmware and calibration data, which are not in this repository. `7` starts only what both radios share, without firmware: it reads the numbers, the supplies and the settings back and switches it off again. |
| `malum_connsys_rounds` | `1` | How often `malum_connsys=5`, `6` and `7` start the radio from nothing. With `7` in turn for Wi-Fi, for Bluetooth and for both. |
| `malum_wifi` | off | `1`: macOS's Wi-Fi interface with the device's radio. Not together with `malum_connsys`. |
| `malum_wifi_refuse` | `0` | MT6893, a test: that many of the first starts of the Wi-Fi are refused, to see that it is tried again. |
| `malum_safety` | `1` | `pack.py` puts it into every image for the device, and with it the safety layer and the loader's part of it, the fan: `--safety on` (default), `night` or `none`. `1`: on. `0`: no watching, the fan stays at full speed, the amplifiers are still switched off. `2`: watch and control the fan, but only report what would switch the power off. |
| `malum_fan_busy` | `70` | Percent, 30 to 100: the fan at full load, while the clocks follow the load. It follows the board's temperature: 30 % when cool, this speed from 44 to 51.5 C, the whole fan from 53 C. Also the whole fan when the chip reaches 85 C, stays above 82 C for minutes, when the clocks do not come down as asked, when the board's reading does not move for 5 minutes, and 3 s after a sensor has gone silent (5 s if a sensor of the chip repeats itself; the clocks go down at once). No effect with `malum_fan_max` below 100. The board gets up to 2 C warmer than with the whole fan: use it with `malum_charge`, which then gives the battery less current. A root program can set the fan for a measurement (`MALUM_FAN_TEST`): if it dies, the whole fan runs from 10 s later for 10 minutes, then these rules apply again. |
| `malum_fan_max` | `100` | Percent, 30 or more: the fan never runs faster, **not even when it is hot or a sensor fails**. For short tests; `pack.py --fan-max` sets it for the loader too. |
| `malum_cpu` | `0` | `1` lets the cores' clocks go up, `mt6893_clock.cpp`. Every 2 s one row of the table that Linux gave the clock firmware, below 70 C. From 80 C one row down with every reading (100 ms), first for the cores that are the most rows above the loader's, so the big ones first and then all, from 85 C the rows that the loader asked for, from 90 C the slowest ones. Above 3 A one row down a second. Also back to the loader's rows at 21 C, below 3.60 V, above 5 A, without a fresh reading, before a power off and in a panic. The fan follows `malum_fan_busy` meanwhile. Needs `malum_safety=1` with the whole fan. After a start without Linux it first starts the clock firmware, `mt6893_clock_start.cpp`, with the chip maker's clocks and the voltages of `malum_cpu_eem`; whatever is in doubt leaves the bootloader's clocks and says why (`[MT6893-CPU]`). A fault after the firmware has started leaves the slowest rows until a restart. That works on the device. `2` pretends, for QEMU. |
| `malum_charge` | `0` | MT6893: `1` reads the charger once a second, logs changes, and writes only against heat: from 45 C at the board the battery gets 500 mA at most, until 42 C; from 57 C, or without temperatures for 5 s, the input is 500 mA too, until 55 C, or until five good temperature readings in a row. Then both are what they were before. If the charger itself says that it is hot, the same for a minute from then on. A supply that is plugged in after one was pulled while its limit was low gets what its CC pin offers, 1.5 A and the old limit at most. With a contract for more than 5 V only the battery's current goes down, in every mode. `2` also lets the input limit follow the supply, up to 1.5 A. `3` goes up to 2.5 A if the source offers 3 A, and also lets the battery take up to 1.5 A, while the board is below 45 C and the second charger is known to be off; else 500 mA. |
| `malum_charge_sim` | `0` | For QEMU, with `malum_charge`: a charger that is not there. `1` a good supply, `2` a weak one, `3` one that comes and goes, `4` none, `5` one that the charger loses again and again while its voltage stays, `6` plugs of three sizes both ways up, some pulled at a bad moment. |
| `malum_port` | `0` | MT6893, with `malum_charge`: `1` makes the USB-C port ready for a new plug, either way up, once the supply that Linux left has been unplugged, and lets the input limit follow the new source: what its CC pin offers, 1.5 A at most (2.5 A with `malum_charge=3`), 0.5 A if it says nothing. USB Power Delivery is `malum_pd`. Works on the device, with a hub and with a charger plugged in directly. |
| `malum_pd` | `0` | MT6893, only with `malum_charge=3`: `1` asks a supply for 9 V by USB Power Delivery, 2 A at most, and never for another voltage. Before a halt or restart the port goes back to 5 V. After a start from Linux the supply has to be unplugged once first. Works on the device with one charger behind one hub. |
| `malum_battery` | `0` | MT6893, with `malum_charge`: `1` shows macOS a battery with percent and supply. macOS then uses its settings for laptops, with a sleep after a minute without input; `malum_sleep` prevents it. |
| `malum_sleep` | `0` | MT6893: the system does not sleep, whatever the settings say, since no driver has a way back yet. The display alone may. `1` allows it, for tests. |
| `malum_cpu_labels` | `1` | MT6893: marks the cpu nodes of the I/O Registry as small (`E`) or big (`P`) cores, with their L2 sizes, for programs that show each core. The kernel schedules as before, and `hw.perflevel` does not change. `0`: no labels. `malum_cpu_first_big=N`, for QEMU: core `N` is the first big one, instead of 4. |
| `malum_cpu_first_big` | `4` | Test only, for QEMU, which has one kind of core: the number of the first core that counts as big, for `malum_cpu_labels` and `malum_load_log`. Not for the device, whose cores 4 to 7 are the big ones. |
| `malum_sched_big` | `0` | MT6893: which cores the kernel tries first when a thread wakes up or moves. `0`: they are all equal to it, and it mostly takes the idle one with the lowest number, a small one. `1`: threads with a priority of 46 and more (the program in front, WindowServer, audio) go to an idle big core, also when they already run on a small one: at the end of their time slice, about 10 ms. What is below 31 goes to an idle small one. If there is no such core, any idle one is taken: nothing waits for a kind of core. `2`: big ones first from priority 31 on, which is ordinary work. `3` and `4`: as `1` and `2`, and a big core that becomes idle asks a small one for such a thread: all cores share one queue, so a small one may take a thread before the big core that was woken for it. From 80 C until it is below 75 C no thread prefers a big core. Kernel threads, real-time threads and those bound to a core are left alone. Needs a kernel from this version's `el1_only.py`. With `malum_load_log` it reports how many threads it moved, how often a small one was faster, and how often a big one asked. On the device `1` brought scrolling in Safari from 20.7 to 26.9 pictures per second; `2` to `4` have not been measured. |
| `malum_cpu_mhz` | `2600` | The fastest clock for any cluster. The A55 end at 2000. After a start without Linux the first rows keep to it, too. |
| `malum_cpu_mv` | `1050` | Only after a start without Linux: no row whose supply is higher in the chip maker's table, 850 to 1050. The bus shares the A55's supply, and its row, which the firmware picks, keeps to the same limit. `900` ends at 1525, 1855 and 1938 MHz with the bus at 1092 instead of 1700, `1050` is the whole table. After Linux, which lowers the voltages for the single chip, Linux's table is the limit. |
| `malum_cpu_eem` | `1` | Only with `malum_cpu=1` after a start without Linux. `1`: a block in the chip turns the factory's measurements in the fuses into voltages for this chip, and the firmware gets those, with 18.75 mV added, or 50 mV for the rows that may run in the cold. Never more than the chip maker's voltage, never less than 600 mV. At any doubt every row keeps the maker's voltage, and the log says why. `0`: always the maker's. `2` is for a start after Linux: it writes nothing and compares Linux's table with this calculation (`[MT6893-CPU] COMPARE`). |
| `malum_cpu_eem_sum` | off | The number that the log shows for the fuses' answers of an earlier start (`the detectors answered in ... us, number ...`). If the answers are others this time, the maker's voltages stay. Every device has its own number: take it from the log of that device, never from another one. |
| `malum_load` | `0` | Test only: keeps every core busy with integers and vectors for so many seconds, 900 at most, 20 s after the start, and logs temperatures, fan and measured clocks every 5 s. Needs `malum_safety=1` with the whole fan, and ends by itself at 95 C, below 3.50 V, at a wrong result or a wrong clock. `malum_load_threads`: `8`. `malum_load_plan` with `malum_cpu`: `1` one cluster after the other at its top for 60 s, `2` up until something says no further, `3` up for the whole time, `4` all three in one run of about eleven minutes. |
| `malum_safety_c`, `malum_safety_mv` | `105`, `3450` | The chip's limit in C (70 to 110) and the battery's in mV (3350 to 3800). At 112 C the power is cut at once, without an orderly stop: two readings in a row, 100 ms apart. Also if the chip was over its limit, or its cores cannot be slowed down, and there has been no reading for a second. |
| `malum_safety_log` | `60` | Seconds between two log lines with temperatures, fan and battery. In the first minute 10 at most. |
| `malum_usb_5v` | `0` | MT6893: `1` gives 5 V to a USB device without a supply of its own, never while a cable or a hub gives power, and not below 3.6 V of the battery. Not tried on the device yet, see [USB](#usb). |
| `malum_no_linux` | `0` | MT6893, for tests: `1` has the drivers do after Linux what they else do only after the first bootloader: set up the I2C buses, start the UFS link anew, reset the USB controllers and set up their PHY. Not the 5 V for a USB device: that takes `malum_usb_5v=1`. The sensors stay as Linux left them. |
| `malum_safety_sim` | `0` | Pretends a fault 20 s after the start, for tests: `1` hot chip, `2` empty battery, `3` no temperature sensors, `4` no battery voltage, `5` hot chip and an orderly stop that hangs, `6` the thread stops, `7` a chip that heats by 50 C a second while the clocks are up (`clocks_up()`) and cools by 10 when not, `8` no more readings of the chip, `9` a chip that heats as fast whatever is asked for, `10` one reading of 125 C every second, `11` 106 C and then no more readings. **The power off is real.** |
| `malum_usb` | on | `0` leaves the USB controller alone. `poll` raises its interrupt from a thread, `noplan` leaves out the schedule of interrupt endpoints, both for tests. |
| `malum_pci` | `0` | `1`: the PCIe bridge is the machine's own, not the one emulated for USB. `pack.py --target qemu-disk` sets it. |
| `malum_audio` | `0` | `1`: the device's speakers, headphones and microphone, only with `malum_safety=1`, and with `pack.py --speaker-tuning` unless `malum_audio_jack=3`. Speakers, headphones and microphone work on the device. |
| `malum_audio_jack` | `1` | `3`: headphones only. The amplifiers are locked off until the next boot, which the log says, the image needs no speaker settings, and without a plug there is no sound. The other values are for tests of the plug detection. `2`: changes of its registers are logged with their time while something plays, and the speakers never go on. `0`: it is not used, and **the speakers play even with headphones plugged in**. |
| `malum_audio_test` | `0` | `1` to `9`: the hands-on test instead of the audio device, with `malum_audio=1`, or `malum_audio_sim=1` to look at its text only. See below. |
| `malum_audio_word` | `2` | How the front end reads the ring: `1` 24 bits at the top of a word, `2` 32 bits, as Linux does on the handheld, where that was heard. |
| `malum_audio_phases` | `0` | `1`: record with the phases that the measurement of the microphone's lanes suggests, not with 0 and 0. For comparing on the device. |
| `malum_audio_stall` | `0` | A test: the driver's thread stands still for that many milliseconds, 5000 at most, in its 8th loop. The sound has to end by itself then. |
| `malum_audio_sim` | `0` | `1`: the speakers and the microphone appear, simulated. `2`: also headphones that come and go every 10 s while something plays, to see the volume follow. |
| `malum_audio_loud` | `0` | `1`: headphones as loud as in stock Android at its highest, with `malum_audio_jack=3` or `1`. The speakers are not changed by it. |
| `malum_audio_cap` | `65536`, in a hands-on test `8000` | A lower limit for the samples, out of 65536 of full scale. Only `malum_audio_test=8` takes more than `8000` of the tests: there the gain field is the limit. |
| `malum_clock24` | `0` | `1`: Apple's audio libraries and Swift's sleep get the machine's timer frequency instead of 24 MHz. The device needs it. |
| `malum_objc_tear` | `1` | `0`: leaves `objc_msgSend` as it is, to compare. |
| `malum_usb_keys` | `0` | `1` asks for key presses on the console 45 seconds after USB starts, for 70 seconds, and prints the first 80 changes of the input reports, so also what is typed. Without it they are only counted. |
| `malum_radio_log` | `0` | `N`: prints the newest lines of the Wi-Fi and Bluetooth drivers (5 KiB) again every `N` seconds, at least 5. The device keeps only the start and the last 16 KiB of the console; with 15 one complete copy is among those. For tests. |
| `malum_report` | `1` | MT6893: after a run that ended in a panic, a hang or a freeze, write why and its last lines to `/Library/Logs/Malum-crash-reports.txt`. `0`: no file. See [After a panic, a hang or a freeze](../boards/experimental/retroid-pocket-4-pro/boot/README.md#after-a-panic-a-hang-or-a-freeze). A report after a real panic or hang has not been seen on the device yet. |
| `malum_unfreeze` | `0` | MT6893: watches for a desktop that stands still for good while the kernel goes on. `1`: only a log line. `2`: ends WindowServer, which logs the user out, and restarts the Mac if that does not help, at most twice in a row. A picture that merely does not change is no sign: a picture has to be stuck for 20 s, or somebody has to move the visible pointer for 20 s without an answer, or the display's frames have to stop for 15 s, or WindowServer has to be gone for 2 min. On the device `1` started and gave no false alarm in a run of six minutes. `2` and the pretended faults haven't run there. |
| `malum_unfreeze_sim` | `0` | MT6893, for tests of that: pretends a fault a minute after WindowServer has come. `1`: no picture gets onto the panel, `2`: no answer to the pointer, `3`: no more frames, `4`: as `1`, and the new WindowServer shows nothing. |
| `malum_load_log` | `0` | MT6893: `N` prints every `N` seconds, at least 5, how busy each core was, the kernel, the five busiest processes and all others, WindowServer's busiest thread, chip temperature and fan (100 is one whole core). The shares are CPU time from the kernel's own accounting, as in `top`; until December 29, 2026 they were counted samples and far too high for threads that wake up often. `others` is what the cores did besides those that are named; then how busy the microSD card was, what it read and wrote, how long requests waited, and paging. A third line has the report in short, with the clocks as the hardware reports them, the internal storage's requests with their average and longest wait, and how WindowServer's draws were done. A fourth says where threads ran, by kind: in % of a core by samples, which is not CPU time, how much of it on small cores, and how often a big core was idle or doing low-priority work at that moment. After every second report and at the end, the whole run is printed again in at most 48 such lines (`[H]`, with a line that explains them; a longer run gets two or more reports in each), then the newest 10 lines (`[L]`). |
| `malum_ram_test` | `0` | MT6893: `1` tests nearly all memory, a larger number that many MiB, before the root disk is looked for, and prints how much of each piece it reached (`mt6893_ram.cpp`). About a minute. |
| `malum_ram_only` | `0` | MT6893, with `malum_ram_test`: `1` shows the result for 30 s and restarts, before any driver for a disk starts |
| `malum_ram_step` | `1` | MT6893, with `malum_ram_test`: writes one page of `N`, up to 256; the addresses of all are checked. For QEMU, where memory that nobody touches costs the Mac nothing: with more than 1 the tested memory is not given back |
| `malum_wifi_sim` | `0` | Only in a kext built with `--sim-wifi`. `1` adds a Wi-Fi interface with a simulated radio, `2` also runs a test client that scans, joins and pings. `3` and `4` are `2` with a radio whose first 2 or 7 starts fail. |
| `malum_bluetooth` | off | `1`: macOS's Bluetooth with the device's radio, only in a kext built with `--bluetooth`. Not together with `malum_connsys`. |
| `malum_bt_sim` | `0` | Only in a kext built with `--sim-bt`. `1` adds Bluetooth with a simulated controller, `2` one that dies once after five minutes, `3` one that never starts, `4` one that needs two minutes to start, `5` as `2`, but it stays dead, `6` one with the MT6635's version and Low Energy features. |
| `malum_sd` | `1` | `0` leaves the microSD slot alone. |
| `malum_display` | `0` | MT6893: only `1` in `pack.py --extra-args` puts the display into the image: a 1334x750 framebuffer service and an accelerator for WindowServer, which needs `MalumCpuMetal.bundle`. |
| `malum_display_stats` | `0` | MT6893: every so many seconds, print how many pictures and pixels were shown and what they cost, and how many came 1, 2, 3 or at least 4 refreshes after the one before (a pause on a still screen counts as 4 or more). |
| `malum_cached_pictures` | `1` | MT6893: `0` leaves WindowServer's pictures in write-combined memory while the CPU draws, to compare the cost. |
| `malum_display_drag` | `0` | MT6893: so many seconds after the start, drag a selection on the desktop for 20 s with a mouse of its own, three times, and print the cost. For tests only. |
| `malum_display_drag_x`, `malum_display_drag_y` | in the desktop's free area | MT6893: where that drag presses the button, in points; a window's title bar moves the window. For tests only. |
| `malum_display_gpu` | `1` | MT6893: the Mali turns WindowServer's pictures onto the panel, with `malum_gpu=7`. `0`: the CPU does it. |
| `malum_display_race` | `0` | MT6893, only with the simulated display: `1` takes the display's device tree node out of the registry for a second, the driver has to wait for it; `2` does not wait, which was the fault (WindowServer finds no display). |
| `malum_gpu_apps` | `0` | MT6893, with `malum_gpu=7`: `1` lets the programs named in `mt6893_gpu_client.cpp` use the GPU next to WindowServer, `2` every program. Other values: WindowServer and root only. |
| `malum_display_own_view` | `0` | MT6893: `1` maps the pictures that the CPU has to turn cached although the GPU draws them, and drops their cache lines before reading. Only once the GPU turns none itself. Wrong if a CPU also writes into them. |
| `malum_display_test` | `0` | MT6893: for so many seconds, show a picture, a moving box and a moving pointer without WindowServer, then print the cost and return to the text console. |
| `malum_pad` | `0` | `1` turns on the built-in gamepad. |
| `malum_touch` | `0` | `1` turns on the touchscreen, as a mouse with absolute positions for one finger and a trackpad for more; `2` the mouse alone; `3` as a digitizer, with which taps do not click yet. |
| `malum_gpu` | `0` | `1` prints the state of the Mali-G77's power and clocks, `2` to `6` bring it up step by step and test it (the steps are at the top of `mt6893_gpu.cpp`). `7` lets WindowServer draw with it, through `mt6893_gpu_client.cpp`; if a step fails, the CPU draws. Needs the device tree node of `pack.py --gpu`, which sets the argument too, and for `7` also `malum_display=1` and `MalumG77Metal.bundle` (`drivers/experimental/mali-g77/metal/build_g77_metal.py`). Without `malum_display`, `7` is for root's test programs only (`drivers/experimental/mali-g77/metal/build.sh device`). |
| `malum_gpu_clock` | `0` | With `malum_gpu=7`. `0`: the Mali stays at 350 MHz. `1`: its clock follows the load, 350 to 836 MHz, and goes down from 85 C on; one log line per minute. `4` and `5`: no change of the clock, but a few single jobs, from one that works to the load of the tests, with what the GPU says about each (`4`), or when CPU and GPU see each other's writes (`5`). `2` and `3` are tests for images without a display, whose programs take turns with them (`mt6893_gpu_clock.cpp`): `2` goes through every step, up and down, `3` changes the clock while jobs run, then loads the GPU at 836 MHz for `malum_gpu_clock_s` seconds (`180`). They end at the first wrong result, failed job, failed change or wrong clock, at 78 C, or when a temperature is missing or 5 s old: no more load, 350 MHz, and the watchdog restarts the device. With `malum_safety=2` everything that would switch the power off restarts it too. `2` and `3` have passed on the device. `2` to `5` are only in a kext without radio drivers, as there is no room for both. Before a halt or restart the clock goes back to 350 MHz. A power chip that does not answer in time is asked once more after a second; then the clock stays at 350 MHz until the next start. `1` has run on the device since December 28, 2026. In 20 starts on December 30 it went up and down between 350 and 836 MHz, with the desktop, Safari and WebGL, and no job failed. The chip stayed at 71 C or below in those, so the slowing down from 85 C on had nothing to do. |
| `malum_gpu_order` | `0` | With `malum_gpu=7`, to find out why parts of a picture are missing; the bits add up. `1`: the vertex slot holds one job instead of two. `2`: a vertex job waits for the pixel jobs that were sent before it. `4`: no effect any more; the slot's registers always decide whether the second of two jobs has ended. `8`: with `malum_gpu_clock=1`, the clock changes only while no job is in the hardware. `16`: one job at a time in the whole GPU, and before each one all of its address space is flushed from the MMU and the GPU's caches; slow, and the log says how often. `32`: one job at a time without that flush. `64`: jobs run with thread priority 0 instead of 8. `128`: the priority changes with every load report, and the log says which one it was. Whatever it is, the log has a line `job ends`, and up to eight lines `EARLY END` with the clock of that moment. |
| `malum_gpu_failures` | `0` | With `malum_gpu=7`: after so many failed jobs the GPU stays off until the next start and the CPU draws. `0`: the plug-in alone decides, and tries the GPU again after a pause. |
| `malum_gpu_gl` | `0` | MT6893, with `malum_gpu=7`: `1` lets programs that use Apple's OpenGL draw with the GPU, and gives OpenCL a device. Else Apple's CPU renderer draws for them, and OpenCL has no device. |
| `malum_gpu_desktop_fault` | `0` | With `malum_gpu=7`, a test: so many seconds after the start, four of WindowServer's jobs get an address without memory and fail, and four more two minutes later. The plug-in then has to leave the GPU alone for a while and draw with the CPU, or, once `malum_gpu_failures` is reached, for good. |
| `malum_lock_waits` | `1` | With `malum_gpu=7`: locking a surface waits for the GPU's jobs that use it, for programs whose plug-in relies on that. `0`: no lock waits, and the plug-in waits for the GPU itself, as before. |
| `malum_buttons` | `0` | `1` turns on the volume keys. |
| `malum_heat_warning` | `0` | `1`: macOS is told when the chip or the board is so hot that the clocks go down (fair) or stay down (serious), and programs see it as `ProcessInfo.thermalState`. `pack.py` adds the device tree node that Apple's driver starts on when this is in `--extra-args`; set anywhere else it does nothing. No SMC appears in the registry, and the clocks, the fan and the power off do not depend on it (`mt6893_heat.cpp`). Whether a program is told under load has not been checked on the device. |
| `malum_heat_reset` | `0` | MT6893, for tests: the chip's own reset on overheating, the last net below the limits of `mt6893_safety.cpp` (`mt6893_heat_stop.hpp`). `1`: armed at 117 C for one sensor each of the big cores' two controllers, the little cores' and the GPU's, once the sensors agree with the board's. `2`: a rehearsal on one controller while the reset unit doesn't listen, `3`: on all seven. Has only run against a model. |
| `malum_screen_off` | `0` | MT6893: what rests from ten seconds after macOS has switched the display off until it comes on again or the power key is pressed; the numbers add up. `1`: the CPU stays at its start rows (with `malum_cpu=1`), unless almost a whole core has work for three seconds. `2`: touchscreen and volume keys are read less often. `4`: no interrupt at the end of each frame. `8`: the Mali's shader cores and tiler are off between jobs, its L2 stays on (with `malum_gpu_clock=1`). `16`: nothing rests, but the log says what the battery gave in the dark, as it does with the others: to compare with. Radio, storage, charging, watchdog and the heat protection go on, and macOS does not sleep (`mt6893_screen_off.cpp`). **Only run in QEMU**, which cannot show what it saves. |
| `malum_power_key` | `0` | `1`: the power key wakes the screen, and does nothing while it is on. `2`: macOS gets every press as a Mac's power key and decides what it means. The power chip's own answer to a long press, which cuts the power, stays in both. |
| `malum_backlight` | `1` | `0` leaves the panel's brightness as the loader set it: no slider, no brightness keys, and the panel stays lit while the display sleeps. |
| `malum_backlight_min` | `8` | The slider's lower end, 1 to 60 of 255. |
| `malum_backlight_log` | `0` | `1` prints every change of the brightness with the registers. |
| `malum_rotate` | `0` | How far the picture is turned against landscape, for the gamepad and the touchscreen: `90` is the panel's own portrait picture. |
| `malum_pad_log`, `malum_touch_log`, `malum_buttons_log`, `malum_power_key_log` | `0` | `1` prints what is pressed or touched, for tests. |
| `malum_input_guide` | `0` | `1` leads through a test of a USB keyboard and the gamepad on the panel, `2` of volume keys, touchscreen and the pad's directions. |
| `malum_sd_write` | — | The unique GUID of the outer partition (`lsblk -o NAME,PARTUUID`): macOS sees only the disk nested in it, and may write it. |
| `malum_sd_read` | — | The same disk, read-only. Without either argument macOS sees the whole card, read-only. |
| `malum_sd_write_test` | — | A run number, `1` to `999999999`: **overwrites** parts of that partition with a pattern that contains the number, and reads them back. Only if its GPT name is `MALUM-SCRATCH`, and only with a number that is not on the card yet. |
| `malum_sd_write_speed` | `0` | `1`: **overwrites** the first 36 MiB of the partition given with `malum_sd_write`, only if its GPT name is `MALUM-SCRATCH`, and prints how long writes of different sizes take, and where the time goes. macOS gets no disk. |
| `malum_sd_ddr` | `1` | 1.8 V signalling and DDR50, 48 MB/s on the bus instead of 24; `0` stays with High Speed at 3.3 V. DDR50 is used only if eight reads equal those at low speed. Its receive delay is fixed, in the middle of the 32 steps, which all worked with the one card tried. If it fails, at the start or later, the card is power-cycled and used in High Speed. Needs `malum_sd_power=1`. |
| `malum_sd_sdr104` | `0` | `1` tries SDR104 first: 192 MHz, 96 MB/s on the bus, with 8 mA drivers on the card's pins. It is used only if a sweep finds safe receive delays and repeated reads equal those at low speed. If it fails, at the start or later, or after four errors that a repeat could mend, the card is power-cycled and used in DDR50 (High Speed with `malum_sd_ddr=0`). Needs `malum_sd_power=1`. |
| `malum_i2c_log` | `0` | MT6893: `1` counts what the I2C buses do and prints it after 10, 100, 1000... transactions: failures, reads whose DMA channel stayed busy, the events of good transactions, the time for each. |
| `malum_i2c_speed` | `0` | MT6893: `1` measures at the start how long one more byte takes on each I2C bus, with reads only, and prints the speed. Means something only after a start without Linux. |
| `malum_i2c_slow` | `0` | MT6893, for tests: a sum of `1` for I2C3, `2` for I2C5, `4` for I2C7 and `8` for I2C0. Those buses divide their clock by 5 in the controller, after a start without Linux; else they run about five times faster than they are set. |
| `malum_i2c_strict` | `0` | MT6893: `1` makes an I2C read behind a register number fail if its DMA channel stays busy after the transaction. By default the bytes are taken as they lie in memory, and counted. |
| `malum_sd_power` | `1` | `0` skips the power cycle of the card and all I2C traffic to the MT6360. The card must then be powered already. |
| `malum_sd_check` | — | `LBA:COUNT,...` in decimal blocks: reads these ranges at the start and prints their CRC-32 (as Python's `zlib.crc32`) and the speed, then the disks found on the card. |
| `malum_ufs` | `0` | `1` turns the UFS driver on. |
| `malum_ufs_write` | — | The unique GUID of a partition of the UFS unit: macOS sees only the disk nested in it, and may write it. |
| `malum_ufs_read` | — | The same disk, read-only. |
| `malum_ufs_write_test` | — | As `malum_sd_write_test`, for the UFS unit: **overwrites** parts of a partition named `MALUM-SCRATCH`, or in the `--ufs-userdata` build of `userdata`, unless its start looks like a disk of macOS. |
| `malum_ufs_check` | — | `LBA:COUNT,...` in blocks of 4096 bytes: reads these ranges at the start and prints their CRC-32 and the speed. |
| `malum_ufs_bench` | — | MiB to read from the start of the unit at several sizes and queue depths, to compare speeds. Writes nothing. |
| `malum_ufs_cold` | `0` | `1` lets any but the read-only build start the link itself. The read-only build says that it does not, and stays off. |
| `malum_ufs_gear` | `4` | The highest gear for that, `0` stays in the slow mode. |
| `malum_ufs_fault` | `0` | For a test of the recovery: that many seconds after the start the driver resets the controller once, as after a fatal error, at a moment when requests are open and all written data is stored. The link has to start again and the requests have to end well. Needs `malum_ufs_cold=1`. Only run against a model so far. |
| `malum_ufs_log` | `0` | `1`: each line of the UFS driver is printed again with a number and a CRC-32, at once and three times later. A reset turns over bits in the memory that holds the console; `boards/experimental/retroid-pocket-4-pro/boot/ufs_lines.py LOG` finds the good copies and says if one is missing. |
| `malum_ufs_irq` | `1` | `0` polls. An interrupt that goes missing three times in a row has the same effect. |
| `rd` | — | With `rd=md...` the card is registered only after the root is found, as is any card without an APFS partition. |

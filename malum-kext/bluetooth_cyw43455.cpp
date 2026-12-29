/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
/* Raspberry Pi 5 (BCM2712) onboard Bluetooth (Broadcom/Infineon CYW43455)
 * H4 UART driver for macOS 27.2.1.
 */

#include "bluetooth_cyw43455.hpp"
#include "bt_address.hpp"
#include "bt_h4.hpp"
#include "bt_hci.hpp"
#include "bt_serial_port.hpp"
#include "bt_uart.hpp"
#include "eth_rp1_macb.hpp"
#include "malum_platform.hpp"
#include "radio_boot_data.hpp"
#include "radio_pins.hpp"
#include "radio_policy.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace malum::bt {

namespace {

/* --------------------------------------------------------------------------
 * BCM2712 Bluetooth Hardware Addresses (verified from bcm2712-rpi-5-b.dtb)
 * -------------------------------------------------------------------------- */
inline constexpr uint64_t kPinctrlPhys = 0x107d504100ULL;
inline constexpr uint64_t kGioPhys = 0x107d508500ULL;
inline constexpr uint64_t kUartaPhys = 0x107d50c000ULL;

/* brcmstb-gpio bank 0 registers (BT_ON = GPIO 29, active HIGH) */
inline constexpr uint32_t kGioOden = 0x00u;
inline constexpr uint32_t kGioData = 0x04u;
inline constexpr uint32_t kGioIodir = 0x08u; /* 0 = output, 1 = input */
inline constexpr uint32_t kBtOnBit = 1u << 29;

/* uarta is GIC SPI 276 in bcm2712-rpi-5-b.dtb, level-high. malum_pack.py describes it as /arm-io/bt-uart. */
inline constexpr uint32_t kUartIntId = 308u;
inline constexpr uint64_t kSpiRelaySet = 0x77770008ULL; /* EL2 call that relays a GIC-400 SPI to the kernel */

inline constexpr uint32_t kUartClkHz = 96000000u; /* clk_sw_baud = 0x5b8d800 */
inline constexpr uint32_t kBaudInit = 115200u;
inline constexpr uint32_t kBaudHigh = 3000000u;

/* --------------------------------------------------------------------------
 * Driver state (dynamically allocated; static RW holds only pointers/meta)
 * -------------------------------------------------------------------------- */
struct BtUartService : SerialPort {
    MmioRegion pinctrl;
    MmioRegion gio;
    MmioRegion uarta;
    MmioRegion hcd; /* staged firmware, mapped for the whole boot so the chip can be reloaded */
    uint32_t hcd_bytes;

    bool hw_ready;

    /* The UART side: FIFOs, their rings and the interrupt. hw_lock is taken in the interrupt handler, so
     * threads hold it with interrupts off (UartGuard). It nests inside `lock`, never around it. */
    UartPort *port;
    IOSimpleLock *hw_lock;
    IOService *irq_nub;
    bool irq_testing;
    uint32_t irq_test_hits;
    bool wake_pending;
    bool tx_backlog; /* the TX ring holds more than the port's own ring could take */

    LinkJournal journal;
    ScoRoute sco;
    uint64_t sco_deadline_us;
    uint16_t acl_size, acl_slots; /* the controller's own buffers, for the self-test */
    uint64_t published_us, published_bytes;
    uint32_t published_changes;

    H4Receive receiver;
    H4Commands sent;
    ChipReports reports;

    uint32_t wake_event;
};

BtUartService *g_bt = nullptr;

/* --------------------------------------------------------------------------
 * Low-level BCM2712 pinctrl, GIO, and 16550A uarta helpers
 * -------------------------------------------------------------------------- */
void rwm32(const MmioRegion &r, uint32_t off, uint32_t mask, uint32_t val) noexcept {
    (void)radio::update_pins(r, off, mask, val); /* shared with Wi-Fi and the power button */
}

void configure_pinctrl(const MmioRegion &pinctrl, bool is_d0) noexcept {
    if (is_d0) {
        /* BCM2712 D0 (Pi 5 rev 1.1+):
         *   mux reg 2 (+0x08): GPIO 24..27 (bits 0..15) -> fsel=4 (uart0); GPIO 29 (bits 20..23) -> 0 (gpio)
         *   pad reg 5 (+0x14): GPIO 24 (12..13)=NONE(0), 25 (14..15)=UP(2), 26 (16..17)=NONE(0), 27 (18..19)=UP(2) */
        rwm32(pinctrl, 0x08u, 0x00f0ffffu, 0x00004444u);
        rwm32(pinctrl, 0x14u, 0x000ff000u, (0u << 12) | (2u << 14) | (0u << 16) | (2u << 18));
    } else {
        /* BCM2712 C0 (Pi 5 rev 1.0):
         *   mux reg 3 (+0x0c): GPIO 24 (0..3)=3 (uart0), 25..27 (4..15)=4 (uart0), 29 (20..23)=0 (gpio)
         *   pad reg 9 (+0x24): GPIO 24 (2..3)=NONE(0), 25 (4..5)=UP(2), 26 (6..7)=NONE(0), 27 (8..9)=UP(2) */
        rwm32(pinctrl, 0x0cu, 0x00f0ffffu, 0x00004443u);
        rwm32(pinctrl, 0x24u, 0x000003fcu, (0u << 2) | (2u << 4) | (0u << 6) | (2u << 8));
    }
}

void power_cycle_cyw43455(const MmioRegion &gio) noexcept {
    /* Push-pull output on GPIO 29 (BT_ON, active HIGH): LOW 50 ms -> HIGH 150 ms */
    rwm32(gio, kGioOden, kBtOnBit, 0u);
    rwm32(gio, kGioData, kBtOnBit, 0u);
    rwm32(gio, kGioIodir, kBtOnBit, 0u);
    kpi_IOSleep(50u);
    rwm32(gio, kGioData, kBtOnBit, kBtOnBit);
    kpi_IOSleep(150u);
}

void uarta_set_baud(const MmioRegion &uarta, uint32_t baud) noexcept {
    uint32_t div = (kUartClkHz + baud * 8u) / (baud * 16u);
    if (div == 0u) div = 1u;
    /* Wait briefly for TX shift register empty before changing divisor */
    const uint64_t t0 = now_usec();
    while ((uarta.rd32(uart::kLsr) & uart::kLsrIdle) == 0u) {
        if (now_usec() - t0 > 50000ULL) break;
        udelay(10u);
    }
    uarta.wr32(uart::kIer, 0x00u);
    uarta.wr32(uart::kLcr, uart::kLcr8n1 | uart::kLcrDlab);
    uarta.wr32(uart::kData, div & 0xffu);
    uarta.wr32(uart::kIer, (div >> 8) & 0xffu);
    uarta.wr32(uart::kLcr, uart::kLcr8n1);
    uarta.wr32(uart::kFcr, uart::kFcrEnableClear);
    uarta.wr32(uart::kMcr, uart::kMcrRun);
    /* Drain any stale bytes */
    for (uint32_t i = 0; i < 64u; ++i) {
        if ((uarta.rd32(uart::kLsr) & uart::kLsrData) == 0u) break;
        (void)uarta.rd32(uart::kData);
    }
}

bool uarta_tx_byte_poll(const MmioRegion &uarta, uint8_t b, uint32_t timeout_us) noexcept {
    const uint64_t t0 = now_usec();
    for (;;) {
        if ((uarta.rd32(uart::kLsr) & uart::kLsrTxEmpty) != 0u) {
            uarta.wr32(uart::kData, b);
            return true;
        }
        if ((now_usec() - t0) >= timeout_us) return false;
        udelay(2u);
    }
}

bool uarta_rx_byte_poll(const MmioRegion &uarta, uint8_t *out, uint32_t timeout_us) noexcept {
    const uint64_t t0 = now_usec();
    for (;;) {
        if ((uarta.rd32(uart::kLsr) & uart::kLsrData) != 0u) {
            *out = static_cast<uint8_t>(uarta.rd32(uart::kData) & 0xffu);
            return true;
        }
        if ((now_usec() - t0) >= timeout_us) return false;
        if ((now_usec() - t0) > 2000ULL) {
            kpi_IOSleep(1u);
        } else {
            udelay(10u);
        }
    }
}

/* Synchronous H4 HCI command exchange used exclusively during kernel firmware bringup.
 * Writes [0x01, op_lo, op_hi, len, payload...] and waits for Command Complete (0x04 0x0E)
 * matching opcode. Copies event parameters [num_pkts, op_lo, op_hi, status, ...] to resp. */
bool hci_cmd_sync(const MmioRegion &uarta, uint16_t opcode, const uint8_t *params, uint8_t param_len,
                  uint8_t *resp, uint32_t resp_cap, uint32_t *resp_len, uint32_t timeout_ms) noexcept {
    const uint8_t hdr[4] = {
        0x01u,
        static_cast<uint8_t>(opcode & 0xffu),
        static_cast<uint8_t>((opcode >> 8) & 0xffu),
        param_len,
    };
    for (uint32_t i = 0; i < 4u; ++i) {
        if (!uarta_tx_byte_poll(uarta, hdr[i], 200000u)) return false;
    }
    for (uint32_t i = 0; i < param_len; ++i) {
        if (!uarta_tx_byte_poll(uarta, params[i], 200000u)) return false;
    }

    const uint64_t deadline = now_usec() + static_cast<uint64_t>(timeout_ms) * 1000ULL;
    while (now_usec() < deadline) {
        const uint64_t rem = deadline - now_usec();
        uint8_t pkt_type = 0;
        if (!uarta_rx_byte_poll(uarta, &pkt_type, static_cast<uint32_t>(rem > 500000ULL ? 500000ULL : rem))) {
            continue;
        }
        if (pkt_type != 0x04u) continue; /* Wait for H4 Event */

        uint8_t evt_code = 0, evt_len = 0;
        if (!uarta_rx_byte_poll(uarta, &evt_code, 200000u)) return false;
        if (!uarta_rx_byte_poll(uarta, &evt_len, 200000u)) return false;

        uint8_t buf[256];
        for (uint32_t i = 0; i < evt_len; ++i) {
            if (!uarta_rx_byte_poll(uarta, &buf[i], 200000u)) return false;
        }

        if (evt_code == 0x0eu && evt_len >= 4u) {
            const uint16_t rsp_op = static_cast<uint16_t>(buf[1]) | (static_cast<uint16_t>(buf[2]) << 8);
            if (rsp_op == opcode) {
                if (resp && resp_cap > 0u) {
                    const uint32_t n = (evt_len < resp_cap) ? evt_len : resp_cap;
                    mem_copy(resp, buf, n);
                }
                if (resp_len) *resp_len = evt_len;
                return buf[3] == 0x00u; /* status == Success */
            }
        }
    }
    return false;
}

bool hci_reset_retry(const MmioRegion &uarta, uint32_t attempts) noexcept {
    uint8_t resp[16];
    uint32_t rlen = 0;
    for (uint32_t i = 0; i < attempts; ++i) {
        if (hci_cmd_sync(uarta, 0x0c03u, nullptr, 0u, resp, sizeof(resp), &rlen, 350u)) {
            return true;
        }
        kpi_IOSleep(50u);
    }
    return false;
}

bool hci_set_baud(const MmioRegion &uarta, uint32_t baud) noexcept {
    const uint8_t p[6] = {
        0x00u,
        0x00u,
        static_cast<uint8_t>(baud & 0xffu),
        static_cast<uint8_t>((baud >> 8) & 0xffu),
        static_cast<uint8_t>((baud >> 16) & 0xffu),
        static_cast<uint8_t>((baud >> 24) & 0xffu),
    };
    uint8_t resp[16];
    uint32_t rlen = 0;
    if (!hci_cmd_sync(uarta, 0xfc18u, p, 6u, resp, sizeof(resp), &rlen, 500u)) {
        return false;
    }
    kpi_IOSleep(10u);
    uarta_set_baud(uarta, baud);
    kpi_IOSleep(10u);
    return true;
}

bool map_hcd(MmioRegion &hcd, boot::BluetoothHcdDescriptor &desc) noexcept {
    IORegistryEntry *chosen = kpi_IOBSDRegistryEntryForDeviceTree(const_cast<char *>("/chosen"));
    if (!chosen) return false;
    OSObject *property = kpi_IORegistryEntry_copyProperty(chosen, "pi5-bluetooth-hcd");
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(chosen));
    if (!property) return false;
    bool valid = false;
    if (kpi_OSMetaClassBase_metaCast(property, "OSData")) {
        valid = boot::parse_bluetooth_hcd_descriptor(
            static_cast<const uint8_t *>(kpi_OSData_getBytesNoCopy(property)), kpi_OSData_getLength(property),
            desc);
    }
    kpi_OSObject_release(property);
    if (!valid) return false;
    const uint32_t map_size = (desc.size + 3u) & ~3u;
    if (!hcd.map(desc.pa, map_size)) return false;
    const auto crc = boot::firmware_crc32([&hcd](uint32_t off) { return hcd.rd32(off); }, desc.size);
    if (crc != desc.crc32) return false;
    klog("[MALUM-BT] HCD handoff verified (bytes=%u crc32=%08x)\n", desc.size, crc);
    return true;
}

/* From the device tree the Pi's firmware handed to Stage-1, see bt_address.hpp. */
bool firmware_address(uint8_t (&out)[6]) noexcept {
    IORegistryEntry *chosen = kpi_IOBSDRegistryEntryForDeviceTree(const_cast<char *>("/chosen"));
    if (!chosen) return false;
    OSObject *property = kpi_IORegistryEntry_copyProperty(chosen, "firmware-fdt");
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(chosen));
    if (!property) return false;
    uint64_t pa = 0u, size = 0u;
    if (kpi_OSMetaClassBase_metaCast(property, "OSData") && kpi_OSData_getLength(property) == 16u) {
        const auto *bytes = static_cast<const uint8_t *>(kpi_OSData_getBytesNoCopy(property));
        pa = boot::load_le32(bytes) | (static_cast<uint64_t>(boot::load_le32(bytes + 4)) << 32);
        size = boot::load_le32(bytes + 8) | (static_cast<uint64_t>(boot::load_le32(bytes + 12)) << 32);
    }
    kpi_OSObject_release(property);
    if (!firmware::range_valid(pa, size)) return false;
    MmioRegion fdt;
    const auto bytes = static_cast<uint32_t>(size);
    if (!fdt.map(pa, bytes)) return false;
    auto *copy = static_cast<uint8_t *>(kpi_IOMallocData(bytes));
    if (!copy) return false;
    boot::copy_bytes([&fdt](uint32_t off) { return fdt.rd32(off); }, 0u, copy, bytes);
    const bool found = address_from_fdt(copy, bytes, out);
    kpi_IOFreeData(copy, bytes);
    return found;
}

bool upload_cyw43455_firmware(const MmioRegion &uarta, const MmioRegion &hcd, uint32_t hcd_bytes) noexcept {
    uint8_t resp[32];
    uint32_t rlen = 0;

    /* 1. Initial HCI_Reset in ROM at 115200 */
    if (!hci_reset_retry(uarta, 6u)) {
        klog("[MALUM-BT] CYW43455 ROM HCI_Reset failed (LSR=0x%x MSR=0x%x)\n", uarta.rd32(uart::kLsr),
             uarta.rd32(uart::kMsr));
        return false;
    }

    /* 2. Switch ROM UART to 3 Mbps for fast (~250 ms) firmware upload */
    const bool fast_dl = hci_set_baud(uarta, kBaudHigh);
    klog("[MALUM-BT] CYW43455 ROM ready (download baud=%u)\n", fast_dl ? kBaudHigh : kBaudInit);

    /* 3. Enter Broadcom minidriver download mode (0xfc2e) + required 50 ms settle */
    if (!hci_cmd_sync(uarta, 0xfc2eu, nullptr, 0u, resp, sizeof(resp), &rlen, 500u)) {
        klog("[MALUM-BT] BCM_DOWNLOAD_MINIDRIVER (0xfc2e) failed\n");
        return false;
    }
    kpi_IOSleep(50u);

    /* 4. Stream the verified HCD records from the boot reservation. */
    uint32_t off = 0u;
    uint32_t rec = 0u;
    auto word = [&hcd](uint32_t offset) { return hcd.rd32(offset); };
    uint8_t parameter[255];
    while (off < hcd_bytes) {
        uint8_t header[3];
        if (hcd_bytes - off < sizeof(header)) return false;
        boot::copy_bytes(word, off, header, sizeof(header));
        const uint16_t op = static_cast<uint16_t>(header[0]) | (static_cast<uint16_t>(header[1]) << 8);
        const uint8_t plen = header[2];
        if (off + 3u + plen > hcd_bytes) {
            klog("[MALUM-BT] HCD truncated at rec=%u off=%u\n", rec, off);
            return false;
        }
        boot::copy_bytes(word, off + 3u, parameter, plen);
        if (!hci_cmd_sync(uarta, op, parameter, plen, resp, sizeof(resp), &rlen, 1000u)) {
            klog("[MALUM-BT] HCD record %u (op=0x%04x len=%u) failed\n", rec, op, plen);
            return false;
        }
        off += 3u + plen;
        ++rec;
    }

    /* 5. RAM firmware launches at 115200 baud after Launch_RAM (0xfc4e) */
    uarta_set_baud(uarta, kBaudInit);
    kpi_IOSleep(250u);
    uarta_set_baud(uarta, kBaudInit);

    if (!hci_reset_retry(uarta, 6u)) {
        klog("[MALUM-BT] Post-firmware HCI_Reset failed at 115200\n");
        return false;
    }

    /* 6. Read and log active firmware version */
    if (hci_cmd_sync(uarta, 0x1001u, nullptr, 0u, resp, sizeof(resp), &rlen, 500u) && rlen >= 12u) {
        const uint16_t hci_rev = static_cast<uint16_t>(resp[5]) | (static_cast<uint16_t>(resp[6]) << 8);
        const uint16_t mfr = static_cast<uint16_t>(resp[8]) | (static_cast<uint16_t>(resp[9]) << 8);
        const uint16_t lmp_sub = static_cast<uint16_t>(resp[10]) | (static_cast<uint16_t>(resp[11]) << 8);
        klog("[MALUM-BT] CYW43455 firmware live (%u records, %u B): HCI=0x%02x rev=0x%04x mfr=0x%04x "
             "LMP_sub=0x%04x\n",
             rec, hcd_bytes, resp[4], hci_rev, mfr, lmp_sub);
    }

    /* HCI_LE_Read_Local_Supported_Features: bit 8 of the feature mask is the LE 2M PHY, bit 11 LE Coded. */
    if (hci_cmd_sync(uarta, 0x2003u, nullptr, 0u, resp, sizeof(resp), &rlen, 500u) && rlen >= 12u) {
        const uint32_t le = resp[4] | (static_cast<uint32_t>(resp[5]) << 8) |
                            (static_cast<uint32_t>(resp[6]) << 16) | (static_cast<uint32_t>(resp[7]) << 24);
        klog("[MALUM-BT] LE features=0x%08x (2M PHY=%u Coded PHY=%u)\n", le, (le >> 8) & 1u, (le >> 11) & 1u);
    }

    /* 7. The address (0xfc01 takes it LSB first): the one the Pi's firmware assigned to this board, or else one
     * derived from the Ethernet address. */
    uint8_t address[6];
    const char *source = "assigned by the Pi firmware";
    if (!firmware_address(address)) {
        uint8_t mac[6] = {};
        if (!mbox::get_board_mac(mac)) eth::get_mac_address(mac);
        if ((mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0u) {
            source = "derived from the Ethernet address";
            mac[5] ^= 0x01u; /* distinct from en0 */
        } else {
            source = "fixed default";
            constexpr uint8_t kDefault[6] = {0x02u, 0x27u, 0x12u, 0x43u, 0x45u, 0x55u};
            mem_copy(mac, kDefault, sizeof(mac));
        }
        for (uint32_t i = 0; i < 6u; ++i)
            address[i] = mac[5u - i];
    }
    if (hci_cmd_sync(uarta, 0xfc01u, address, 6u, resp, sizeof(resp), &rlen, 500u)) {
        klog("[MALUM-BT] BD_ADDR set (%s)\n", source);
    }

    /* 8. Switch operational H4 UART link to 3,000,000 baud (matches macOS BM3UART) */
    if (!hci_set_baud(uarta, kBaudHigh)) {
        klog("[MALUM-BT] Failed to switch CYW43455 operational baud to 3000000\n");
        return false;
    }
    if (!hci_reset_retry(uarta, 4u)) {
        klog("[MALUM-BT] HCI_Reset verification failed at 3000000 baud\n");
        return false;
    }
    klog("[MALUM-BT] Operational 3,000,000 baud H4 link verified\n");
    return true;
}

void publish_bytes(BtUartService *s, const char *key, const void *bytes, uint32_t size) noexcept {
    auto *data = reinterpret_cast<OSObject *>(kpi_OSData_withBytes(bytes, size));
    if (!data) return;
    kpi_IORegistryEntry_setPropObj(s, key, data);
    kpi_OSObject_release(data);
}

/* Asks the freshly loaded controller what it can do and publishes the answers. Reads only. */
void publish_capabilities(BtUartService *s) noexcept {
    uint8_t reply[128];
    for (const auto &query : kCapabilityQueries) {
        uint32_t size = 0u;
        const bool ok = hci_cmd_sync(s->uarta, query.opcode, &query.parameter, query.parameters, reply,
                                     sizeof(reply), &size, 300u);
        if (size < 4u || size > sizeof(reply)) continue;
        publish_bytes(s, query.key, reply + 3, size - 3u); /* status, then the return parameters */
        if (ok && query.opcode == hci::kReadBufferSize && size >= 11u) {
            s->acl_size = static_cast<uint16_t>(reply[4] | (reply[5] << 8));
            s->acl_slots = static_cast<uint16_t>(reply[7] | (reply[8] << 8));
        }
    }
}

/* Only the first byte of the route changes; the rest describes the PCM port and stays as the chip had it. */
void route_voice_to_hci(BtUartService *s) noexcept {
    uint8_t reply[16];
    uint32_t size = 0u;
    auto &sco = s->sco;
    sco.keep = false;
    const char *result = "not supported by the controller";
    if (hci_cmd_sync(s->uarta, hci::kReadScoRoute, nullptr, 0u, reply, sizeof(reply), &size, 300u) &&
        size >= 9u) {
        mem_copy(sco.route, reply + 4, sizeof(sco.route));
        sco.route[0] = 1u;
        auto write = [&]() {
            return hci_cmd_sync(s->uarta, hci::kWriteScoRoute, sco.route, sizeof(sco.route), nullptr, 0u,
                                nullptr, 300u);
        };
        if (!write()) {
            result = "refused by the controller";
        } else if (hci_reset_retry(s->uarta, 2u) && hci_cmd_sync(s->uarta, hci::kReadScoRoute, nullptr, 0u,
                                                                 reply, sizeof(reply), &size, 300u)) {
            sco.keep = reply[4] != 1u;
            result = sco.keep ? "HCI, written again after each reset" : "HCI, kept over a reset";
            if (sco.keep) (void)write();
        } else {
            sco.keep = true;
            result = "HCI, not read back";
        }
    }
    kpi_IORegistryEntry_setPropStr(s, "MalumScoRoute", result);
    klog("[MALUM-BT] voice route: %s\n", result);
}

/* Power cycle, firmware load and switch to 3 Mbaud. A second try covers a chip that missed the first reset. */
bool start_chip(BtUartService *s) noexcept {
    for (uint32_t attempt = 1u; attempt <= 2u; ++attempt) {
        power_cycle_cyw43455(s->gio);
        uarta_set_baud(s->uarta, kBaudInit);
        if (upload_cyw43455_firmware(s->uarta, s->hcd, s->hcd_bytes)) {
            route_voice_to_hci(s);
            return true;
        }
        klog("[MALUM-BT] CYW43455 start failed (attempt %u of 2)\n", attempt);
    }
    return false;
}

/* Before bluetoothd reopens the port: whoever held it last may have closed it with a packet half sent, and the
 * chip would then read the next command as that packet's tail. HCI_Reset gets the link back in step; if the
 * chip does not answer it, reload it. Bounded, so an open() fails instead of hanging. */
bool resync_chip(BtUartService *s) noexcept {
    uarta_set_baud(s->uarta, kBaudHigh); /* also clears both FIFOs */
    if (hci_reset_retry(s->uarta, 2u)) return true;
    klog("[MALUM-BT] no answer to HCI_Reset; reloading the firmware\n");
    return start_chip(s);
}

// The worker is the sole publisher. Never call into IOKit under the UART lock.
void publish_chip_report(BtUartService *s, ChipReports report) noexcept {
    kpi_IORegistryEntry_setPropU64(s, "MalumChipQueries", report.queries, 32u);
    kpi_IORegistryEntry_setPropU64(s, "MalumChipReplies", report.replies, 32u);
    kpi_IORegistryEntry_setPropU64(s, "MalumChipSubstitutions", report.substituted, 32u);
    if (!report.replies) return;
    kpi_IORegistryEntry_setPropU64(s, "MalumLastChipStatus", report.status, 8u);
    kpi_IORegistryEntry_setPropU64(s, "MalumLastChipID", report.chip, 8u);
    kpi_IORegistryEntry_setPropU64(s, "MalumLastChipLength", report.length, 8u);
}

/* What the health check reads: transport errors, and the commands the controller turned down. */
struct HealthReport {
    UartCounters uart;
    LinkJournal journal;
    uint32_t bad_type, sco_rewrites, sco_failures;
    bool interrupts, sco_by_macos;
};

void publish_health(BtUartService *s, const HealthReport &h) noexcept {
    auto number = [s](const char *key, uint64_t value) {
        kpi_IORegistryEntry_setPropU64(s, key, value, 64u);
    };
    number("MalumUartRxBytes", h.uart.rx_bytes);
    number("MalumUartTxBytes", h.uart.tx_bytes);
    number("MalumUartInterrupts", h.uart.interrupts);
    number("MalumUartWakes", h.uart.wakes);
    number("MalumUartOverruns", h.uart.overruns);
    number("MalumUartLineErrors", h.uart.line_errors);
    number("MalumUartRxPaused", h.uart.rx_paused);
    number("MalumUartLate", h.uart.late);
    number("MalumH4BadType", h.bad_type);
    number("MalumHciHardwareErrors", h.journal.hardware_errors);
    number("MalumHciLastHardwareError", h.journal.last_hardware_error);
    number("MalumHciOverflows", h.journal.overflows);
    number("MalumLinkTimeouts", h.journal.link_timeouts);
    number("MalumScoRewrites", h.sco_rewrites);
    number("MalumScoFailures", h.sco_failures);
    kpi_IORegistryEntry_setPropBool(s, "MalumScoRoutedByMacOS", h.sco_by_macos);
    kpi_IORegistryEntry_setPropBool(s, "MalumUartInterruptDriven", h.interrupts);
    if (h.journal.used)
        publish_bytes(s, "MalumHciRefused", h.journal.refused, h.journal.used * sizeof(LinkJournal::Refused));
    if (h.journal.offloads_used)
        publish_bytes(s, "MalumHciOffloads", h.journal.offloads,
                      h.journal.offloads_used * sizeof(LinkJournal::Refused));
    number("MalumLeAddressSet", h.journal.address_set);
    number("MalumLeAddressRefusedBusy", h.journal.address_refused_busy);
    number("MalumLeAddressRefusedIdle", h.journal.address_refused_idle);
    kpi_IORegistryEntry_setPropBool(s, "MalumLeAddressStale", h.journal.address_stale);
}

/* --------------------------------------------------------------------------
 * UART interrupt, and the worker's wait for it
 * -------------------------------------------------------------------------- */
class UartGuard {
  public:
    explicit UartGuard(BtUartService *s) noexcept
        : lock_(s->hw_lock), interrupts_(kpi_ml_set_interrupts_enabled(false)) {
        kpi_IOSimpleLockLock(lock_);
    }
    ~UartGuard() {
        kpi_IOSimpleLockUnlock(lock_);
        kpi_ml_set_interrupts_enabled(interrupts_);
    }
    UartGuard(const UartGuard &) = delete;
    UartGuard &operator=(const UartGuard &) = delete;

  private:
    IOSimpleLock *lock_;
    bool interrupts_;
};

/* Caller holds hw_lock. */
void wake_worker_hw(BtUartService *s) noexcept {
    s->wake_pending = true;
    (void)kpi_thread_wakeup_prim(&s->wake_event, true, 0);
}

void wake_worker(BtUartService *s) noexcept {
    UartGuard hold(s);
    wake_worker_hw(s);
}

void bt_uart_interrupt(OSObject *, void *context, IOService *, int) noexcept {
    auto *s = static_cast<BtUartService *>(context);
    kpi_IOSimpleLockLock(s->hw_lock);
    if (s->irq_testing) {
        s->uarta.wr32(uart::kIer, 0u);
        ++s->irq_test_hits;
    } else {
        auto &port = *s->port;
        (void)port.interrupt(s->uarta);
        if (port.wants_worker() || !port.interrupts || (s->tx_backlog && port.tx.count() <= 512u)) {
            ++port.counters.wakes;
            wake_worker_hw(s);
        }
    }
    kpi_IOSimpleLockUnlock(s->hw_lock);
}

bool relay_uart_interrupt(bool enable) noexcept {
    register uint64_t x0 __asm__("x0") = kSpiRelaySet;
    register uint64_t x1 __asm__("x1") = kUartIntId;
    register uint64_t x2 __asm__("x2") = enable ? 1u : 0u;
    __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
    return x0 == 0u;
}

/* Registers the interrupt and proves it with one transmit-empty interrupt, which an idle UART raises as soon as it
 * is enabled. Without the device tree node, or if nothing arrives, the worker polls instead. */
bool start_uart_interrupt(BtUartService *s) noexcept {
    int wanted = 1;
    (void)kpi_PE_parse_boot_argn("malum_bt_irq", &wanted, sizeof(wanted));
    if (!wanted) return false;
    IORegistryEntry *entry = kpi_IOBSDRegistryEntryForDeviceTree(const_cast<char *>("/arm-io/bt-uart"));
    if (!entry) return false;
    auto *nub = reinterpret_cast<IOService *>(const_cast<OSObject *>(
        kpi_OSMetaClassBase_metaCast(reinterpret_cast<const OSObject *>(entry), "IOService")));
    if (!nub || kpi_IOService_registerInterrupt(nub, 0, reinterpret_cast<OSObject *>(nub), bt_uart_interrupt,
                                                s) != kIOReturnSuccess) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
        return false;
    }
    uint32_t hits = 0u;
    if (kpi_IOService_enableInterrupt(nub, 0) == kIOReturnSuccess) {
        if (relay_uart_interrupt(true)) {
            {
                UartGuard hold(s);
                s->irq_testing = true;
                s->uarta.wr32(uart::kIer, uart::kIerTx);
            }
            for (uint32_t ms = 0; ms < 20u && !hits; ++ms) {
                kpi_IOSleep(1u);
                UartGuard hold(s);
                hits = s->irq_test_hits;
            }
            UartGuard hold(s);
            s->uarta.wr32(uart::kIer, 0u);
            s->irq_testing = false;
        }
        if (hits) {
            s->irq_nub = nub; /* keeps the reference */
            return true;
        }
        (void)kpi_IOService_disableInterrupt(nub, 0);
        (void)relay_uart_interrupt(false);
    }
    (void)kpi_IOService_unregisterInterrupt(nub, 0);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
    return false;
}

/* Caller holds s->lock. Nothing moves until the worker starts the port again. */
void stop_uart_locked(BtUartService *s, bool discard) noexcept {
    UartGuard hold(s);
    s->port->stop(s->uarta);
    if (discard) s->port->reset();
    s->tx_backlog = false;
}

/* --------------------------------------------------------------------------
 * The worker: port rings <-> H4 observers <-> the rings that IOSerialFamily uses
 * -------------------------------------------------------------------------- */
bool deliver_event_locked(BtUartService *s, const uint8_t *packet, uint32_t size) noexcept {
    s->journal.note(packet, size);
    if (packet[1] != hci::kEventComplete) return true;
    const auto next = s->sco.command_complete(packet, size, [s](const uint8_t *command, uint32_t count) {
        if (s->tx_count || !s->sent.between()) return false;
        UartGuard hold(s);
        if (s->port->tx.space() < count) return false;
        for (uint32_t i = 0; i < count; ++i)
            s->port->tx.push(command[i]);
        return true;
    });
    if (next == ScoRoute::Next::Hold) s->sco_deadline_us = now_usec() + 300000u;
    if (next == ScoRoute::Next::Swallow) {
        rx_put_locked(s, s->sco.held, s->sco.held_size);
        s->sco.held_size = 0u;
    }
    return next == ScoRoute::Next::Deliver;
}

bool move_rx_locked(BtUartService *s) noexcept {
    bool moved = false;
    uint8_t chunk[256];
    /* One byte can complete an event of 258 bytes, and that plus a held one has to fit. */
    while (kRxRingSize - s->rx_count >= sizeof(chunk) + 300u) {
        uint32_t n = 0u;
        {
            UartGuard hold(s);
            while (n < sizeof(chunk) && s->port->rx.count())
                chunk[n++] = s->port->rx.pop();
            if (!s->port->rx.count()) s->port->packet_ready = false;
        }
        if (!n) break;
        for (uint32_t i = 0; i < n; ++i) {
            s->receiver.receive(
                chunk[i], s->reports,
                [s](const uint8_t *bytes, uint32_t count) { rx_put_locked(s, bytes, count); },
                [s](const uint8_t *packet, uint32_t size) { return deliver_event_locked(s, packet, size); });
        }
        moved = true;
    }
    if (s->sco.held_size && now_usec() >= s->sco_deadline_us) {
        /* The chip did not answer in time; bluetoothd must still see its reset complete. */
        ++s->sco.failures;
        rx_put_locked(s, s->sco.held, s->sco.held_size);
        s->sco.held_size = 0u;
        moved = true;
    }
    if (moved) rx_announce_locked(s);
    return moved;
}

bool move_tx_locked(BtUartService *s) noexcept {
    bool moved = false;
    uint8_t chunk[256];
    while (s->tx_count) {
        uint32_t room = 0u;
        {
            UartGuard hold(s);
            room = s->port->tx.space();
        }
        uint32_t n = 0u;
        while (n < sizeof(chunk) && n < room && s->tx_count) {
            const uint8_t b = s->tx_buf[s->tx_head];
            s->tx_head = (s->tx_head + 1u) % kTxRingSize;
            --s->tx_count;
            chunk[n++] = b;
            if (s->sent.completes(b)) {
                if (s->sent.opcode == 0xfc79u) ++s->reports.queries;
                s->sco.host_command(s->sent.opcode);
                s->journal.sent(s->sent.opcode, s->sent.first);
            }
        }
        if (!n) break;
        UartGuard hold(s);
        for (uint32_t i = 0; i < n; ++i)
            s->port->tx.push(chunk[i]);
        (void)s->port->service(s->uarta);
        moved = true;
    }
    if (moved) tx_update_state_locked(s);
    return moved;
}

/* Releases s->lock, then sleeps until wake_worker() or the time is up. True if the time was up. */
bool wait_for_work_unlock(BtUartService *s, uint64_t ns) noexcept {
    uint64_t now_abs = 0, delta_abs = 0;
    kpi_clock_get_uptime(&now_abs);
    kpi_nanoseconds_to_absolutetime(ns, &delta_abs);
    bool waiting = false;
    {
        UartGuard hold(s);
        if (!s->wake_pending)
            waiting =
                kpi_assert_wait_deadline(&s->wake_event, kThreadUnint, now_abs + delta_abs) == kThreadWaiting;
    }
    kpi_IOLockUnlock(s->lock);
    return waiting && kpi_thread_block(nullptr) == kThreadTimedOut;
}

void bt_io_worker(void *arg) {
    auto *s = static_cast<BtUartService *>(arg);
    auto &port = *s->port;
    /* As the network workers: with every core busy, a mouse or a headset must not wait for a time slice. */
    const int rt = make_current_thread_realtime(2000u, 500u);
    klog("[MALUM-BT] worker real-time policy %s (kr=%d)\n", rt == 0 ? "on" : "FAILED", rt);
    uint64_t last_io_us = now_usec();
    bool timed_out = false;
    auto *health = static_cast<HealthReport *>(kpi_IOMallocData(sizeof(HealthReport)));

    for (;;) {
        kpi_IOLockLock(s->lock);
        if (!s->acquired || !s->active || s->preparing) {
            {
                UartGuard hold(s);
                s->wake_pending = false;
            }
            (void)wait_for_work_unlock(s, 10000000000ULL);
            timed_out = false;
            continue;
        }

        const uint32_t queries = s->reports.queries, replies = s->reports.replies;
        bool interrupts = false;
        {
            UartGuard hold(s);
            s->wake_pending = false;
            port.receiving = !s->is_bluetool; /* BlueTool only ever hears the shim */
            port.transmitting = true;
            const bool found = port.service(s->uarta);
            /* Interrupts passed their test at start, so this counts scheduling accidents. If they really have
             * stopped, go on by polling. */
            if (found && timed_out && port.interrupts && ++port.counters.late >= 16u &&
                port.counters.late > port.counters.interrupts)
                port.interrupts = false;
            interrupts = port.interrupts;
        }
        const bool received = move_rx_locked(s);
        if (received && s->acquired && !s->is_bluetool) mbox::notify_hid_input();
        const bool sent = move_tx_locked(s);
        {
            UartGuard hold(s);
            s->tx_backlog = s->tx_count != 0u;
            (void)port.service(s->uarta); /* the RX ring may have room again */
            /* A packet that ended just now raises no further interrupt. */
            if (port.wants_worker() && kRxRingSize - s->rx_count >= 1024u) s->wake_pending = true;
        }

        const uint64_t now = now_usec();
        if (received || sent) last_io_us = now;
        const auto report = s->reports;
        const bool chip_reported = report.queries != queries || report.replies != replies;
        const uint64_t bytes = port.counters.rx_bytes + port.counters.tx_bytes;
        const bool health_due =
            health && (bytes != s->published_bytes || s->journal.changes != s->published_changes);
        const bool publish = health_due && now - s->published_us >= 2000000u;
        if (publish) {
            {
                UartGuard hold(s);
                health->uart = port.counters;
            }
            health->journal = s->journal;
            health->bad_type = report.bad_type;
            health->sco_rewrites = s->sco.rewrites;
            health->sco_failures = s->sco.failures;
            health->sco_by_macos = s->sco.host_routes;
            health->interrupts = interrupts;
            s->published_us = now;
            s->published_bytes = bytes;
            s->published_changes = s->journal.changes;
        }
        if (received || sent || publish || chip_reported) {
            kpi_IOLockUnlock(s->lock);
            if (chip_reported) publish_chip_report(s, report);
            if (publish) publish_health(s, *health);
            timed_out = false;
            continue;
        }

        const uint64_t idle_us = now - last_io_us;
        if (interrupts) {
            timed_out = wait_for_work_unlock(s, idle_us < 1000000u || health_due ? 20000000u : 250000000u);
        } else if (idle_us < 200u) { /* polling: stay with a burst, a FIFO fills in 50 to 200 us */
            kpi_IOLockUnlock(s->lock);
            udelay(20u);
        } else {
            (void)wait_for_work_unlock(s, idle_us < 50000u ? 1000000u : 4000000u);
        }
    }
}

#ifdef MALUM_BT_TEST
/* Test images only (MALUM_BT_TEST=1 when building the kext): sends packets through the same calls bluetoothd
 * uses while the controller loops them back. Runs before the port is published, once with interrupts and once
 * polling. No radio traffic. */
void run_loopback_test(BtUartService *s, bool interrupts, const char *key) noexcept {
    constexpr uint32_t kPackets = 512u, kChunk = 1024u;
    auto *test = static_cast<LoopbackTest *>(kpi_IOMallocData(sizeof(LoopbackTest)));
    auto *buffer = static_cast<uint8_t *>(kpi_IOMallocData(LoopbackTest::kMaxPacket));
    if (!test || !buffer || !s->acl_size || !s->acl_slots) {
        klog("[MALUM-BT] loopback test skipped (acl=%u x %u)\n", s->acl_size, s->acl_slots);
        return;
    }
    test->begin(s->acl_size, s->acl_slots, kPackets);
    UartCounters before{};
    kpi_IOLockLock(s->lock);
    clear_rings_locked(s);
    s->receiver = {};
    s->sent = {};
    s->sco.open();
    {
        UartGuard hold(s);
        s->port->reset();
        s->port->interrupts = interrupts;
        before = s->port->counters;
    }
    s->acquired = s->active = true;
    kpi_IOLockUnlock(s->lock);
    wake_worker(s);

    uint8_t enter[5] = {1u, hci::kWriteLoopbackMode & 0xffu, hci::kWriteLoopbackMode >> 8, 1u, 1u};
    uint32_t count = 0u;
    (void)bt_enqueue_data(s, enter, sizeof(enter), &count, true);
    uint64_t start = now_usec();
    const uint64_t limit = start + 10000000u;
    bool started = false;
    while (!test->done() && now_usec() < limit) {
        bool worked = false;
        while (bt_dequeue_data(s, buffer, kChunk, &count, 0u) == kIOReturnSuccess && count) {
            for (uint32_t i = 0; i < count; ++i)
                test->receive(buffer[i]);
            worked = true;
        }
        if (!started && test->ready()) {
            started = true;
            start = now_usec();
        }
        while (const uint32_t size = test->next(buffer)) {
            (void)bt_enqueue_data(s, buffer, size, &count, true);
            worked = true;
        }
        if (!worked) kpi_IOSleep(1u);
    }
    const uint64_t took_us = now_usec() - start;

    kpi_IOLockLock(s->lock);
    s->acquired = s->active = false;
    stop_uart_locked(s, true);
    const UartCounters after = s->port->counters;
    clear_rings_locked(s);
    kpi_IOLockUnlock(s->lock);
    klog("[MALUM-BT] loopback test, %s: %s, %u of %u packets of %u bytes back, %u wrong, %llu kB/s each way, "
         "overruns=%u line errors=%u interrupts=%u wakes=%u\n",
         interrupts ? "interrupts" : "polling", !started ? "the controller did not start it" : "ran",
         test->returned, kPackets, test->acl_size, test->wrong,
         static_cast<unsigned long long>(took_us ? test->payload * 1000u / took_us : 0u),
         after.overruns - before.overruns, after.line_errors - before.line_errors,
         after.interrupts - before.interrupts, after.wakes - before.wakes);
    const bool pass = started && test->returned == kPackets && !test->wrong;
    kpi_IORegistryEntry_setPropU64(s, key, pass && took_us ? test->payload * 1000u / took_us : 0u, 32u);
    kpi_IOFreeData(buffer, LoopbackTest::kMaxPacket);
    kpi_IOFreeData(test, sizeof(LoopbackTest));
    (void)resync_chip(s); /* HCI_Reset leaves loopback mode */
}
#endif

/* --------------------------------------------------------------------------
 * What the serial port needs from the UART. Locked: the caller holds s->lock.
 * -------------------------------------------------------------------------- */
void uart_opening_locked(SerialPort &port) {
    auto *s = static_cast<BtUartService *>(&port);
    s->receiver = {};
    s->sent = {};
    s->sco.open();
    stop_uart_locked(s, true);
    if (s->irq_nub) (void)relay_uart_interrupt(true); /* a lost update of the relay mask heals here */
}

void uart_closing_locked(SerialPort &port) {
    auto *s = static_cast<BtUartService *>(&port);
    s->receiver = {};
    s->sent = {};
    stop_uart_locked(s, true);
}

/* Ported from Pectin (github.com/Cosmo/pectin, 93394501) by Cosmo; MIT license.
 * Drop queued TX packets on flush, but finish any packet the chip has already seen the start of
 * so it does not interpret the next command as the missing tail. */
uint32_t uart_flush_tx_locked(SerialPort &port) {
    H4Commands wire = static_cast<BtUartService *>(&port)->sent;
    uint32_t n = 0u;
    while (n < port.tx_count && !wire.idle()) {
        (void)wire.completes(port.tx_buf[(port.tx_head + n) % kTxRingSize]);
        ++n;
    }
    return n;
}

void uart_flush_rx_locked(SerialPort &port) {
    auto *s = static_cast<BtUartService *>(&port);
    s->receiver = {};
    if (s->is_bluetool) return;
    UartGuard hold(s);
    s->port->clear_rx();
    for (uint32_t i = 0; i < 64u; ++i) {
        if ((s->uarta.rd32(uart::kLsr) & uart::kLsrData) == 0u) break;
        (void)s->uarta.rd32(uart::kData);
    }
}

void uart_read_locked(SerialPort &port) {
    auto *s = static_cast<BtUartService *>(&port);
    if (s->port->rx.count()) wake_worker(s); /* it stopped because this ring was full */
}

constexpr SerialBackend kUartBackend{
    .opening = uart_opening_locked,
    .prepare = [](SerialPort &port) { return resync_chip(static_cast<BtUartService *>(&port)); },
    .closing = uart_closing_locked,
    .pause = [](SerialPort &port) { stop_uart_locked(static_cast<BtUartService *>(&port), false); },
    .wake = [](SerialPort &port) { wake_worker(static_cast<BtUartService *>(&port)); },
    .flush_tx = uart_flush_tx_locked,
    .flush_rx = uart_flush_rx_locked,
    .read = uart_read_locked,
};

/* --------------------------------------------------------------------------
 * Async bringup thread (zero impact on IOFindBSDRoot / APFS mount latency)
 * -------------------------------------------------------------------------- */
void bt_bringup_thread(void *arg) {
    auto *s = static_cast<BtUartService *>(arg);
    mbox::Telemetry tel{};
    mbox::query_telemetry(tel);
    const bool is_d0 = board::is_bcm2712_d0(tel.board_rev);
    klog("[MALUM-BT] Bringing up CYW43455 Bluetooth (BCM2712 %s, board_rev=0x%x)\n", is_d0 ? "D0" : "C0",
         tel.board_rev);

    configure_pinctrl(s->pinctrl, is_d0);
    s->port->fifo = probe_fifo(s->uarta, [](uint32_t us) { udelay(us); });
    if (!start_chip(s)) {
        /* bluetoothd then sees what it sees in a virtual machine: no controller, Bluetooth off. */
        show_vm_to_bluetoothd(true);
        klog("[MALUM-BT] CYW43455 bringup failed; BLTH serial port not registered\n");
        return;
    }
    s->hw_ready = true;
    publish_capabilities(s);
    s->port->interrupts = start_uart_interrupt(s);
    kpi_IORegistryEntry_setPropU64(s, "MalumUartFifo", s->port->fifo, 32u);
    kpi_IORegistryEntry_setPropBool(s, "MalumUartInterruptDriven", s->port->interrupts);
    klog("[MALUM-BT] UART FIFO %u bytes, %s\n", s->port->fifo,
         s->port->interrupts ? "interrupt-driven (INTID 308)" : "polled");

    if (!attach_serial_port(*s)) return;

    /* Start UART RX/TX pump thread before publishing BLTH to IOSerialBSDClient */
    kpi_IOCreateThread(bt_io_worker, s);
#ifdef MALUM_BT_TEST
    const bool interrupts = s->port->interrupts;
    if (interrupts) run_loopback_test(s, true, "MalumUartTestInterrupts");
    run_loopback_test(s, false, "MalumUartTestPolling");
    s->port->interrupts = interrupts;
#endif
    publish_serial_port(*s);
}

} // namespace

bool enabled() noexcept {
    int bt = 0;
    const bool present = kpi_PE_parse_boot_argn("malum_bt", &bt, sizeof(bt)) != 0;
    return radio::bluetooth_wanted(present, bt);
}

bool register_bluetooth() noexcept {
    if (!enabled()) return false;
    if (g_bt) return true;

    /* First, so an image without the firmware leaves the pins, the UART and bluetoothd's view alone. */
    MmioRegion hcd;
    boot::BluetoothHcdDescriptor desc{};
    if (!map_hcd(hcd, desc)) {
        klog("[MALUM-BT] no Bluetooth firmware in this image; Bluetooth stays off (see docs/INSTALL.md)\n");
        return false;
    }

    auto *s = static_cast<BtUartService *>(kpi_IOMallocData(sizeof(BtUartService)));
    if (!s) return false;
    mem_zero(s, sizeof(BtUartService));
    s->hcd = hcd;
    s->hcd_bytes = desc.size;

    s->hw_lock = kpi_IOSimpleLockAlloc();
    s->port = static_cast<UartPort *>(kpi_IOMallocData(sizeof(UartPort)));
    if (s->port) mem_zero(s->port, sizeof(UartPort));
    if (!s->hw_lock || !s->port) {
        klog("[MALUM-BT] Failed to allocate the UART's lock and buffers\n");
        return false;
    }

    if (!s->pinctrl.map(kPinctrlPhys, 0x40u) || !s->gio.map(kGioPhys, 0x40u) ||
        !s->uarta.map(kUartaPhys, 0x40u)) {
        klog("[MALUM-BT] Failed to map BCM2712 pinctrl/gio/uarta MMIO\n");
        return false;
    }

    if (!make_serial_port(*s, kUartBackend, "MalumPi5BluetoothUART", sizeof(BtUartService), kBaudHigh))
        return false;

    g_bt = s;
    /* Per-process kern.hv_vmm_present=0 for bluetoothd, so it looks for a UART controller. */
    show_vm_to_bluetoothd(false);
    if (!kpi_IOCreateThread(bt_bringup_thread, s)) {
        show_vm_to_bluetoothd(true);
        return false;
    }
    return true;
}

} // namespace malum::bt

// SPDX-License-Identifier: MIT
/* MT6893 MSDC1 microSD driver and IOBlockStorageDevice service for macOS 27.3.1. Sources of the register
 * facts: mt6893_msdc_proto.hpp.
 *
 * The card is power-cycled and initialised from scratch at 3.3 V. Then 1.8 V signalling and DDR50 (up to 50 MB/s), or,
 * with malum_sd_ddr=0, 4-bit High Speed (up to 25 MB/s). With malum_sd_sdr104=1, SDR104 at 192 MHz comes first (up to
 * 96 MB/s), with stronger pins. Each of the two fast modes is used only after a sweep of the receive delay and
 * after repeated reads that equal those at low speed. If anything about it fails, now or later, the card is power-cycled
 * and used in the next slower one. No SDR50. Transfers go through one 512 KiB bounce buffer with descriptor DMA and
 * are polled, asleep for most of the time; every wait has a deadline. MSDC1 is not cache-coherent and reaches 64 GiB,
 * which covers all RAM here.
 *
 * The card may hold another system. What macOS gets to see (mt6893_write_window.hpp):
 *   - nothing given: the whole card, READ ONLY, for diagnosis;
 *   - malum_sd_write=GUID: only the disk nested in that partition, with 4096-byte blocks. issue() checks on the register
 *     values, right before each command, that a write stays inside the partition;
 *   - malum_sd_read=GUID: the same disk, READ ONLY;
 *   - no disk at all if such an argument is given but anything about it or the card's GPT is wrong.
 * A write completes only after the card has stored it, so there is no write cache: a reset loses only requests that had
 * not completed.
 * malum_sd_write_test=N (the number of the run) fills parts of the partition with a pattern, but only if its GPT name
 * is MALUM-SCRATCH, and shows macOS no disk.
 * Boot-args: malum_sd=0 leaves the slot alone, malum_sd_power=0 skips the card power cycle.
 *
 * malum_sd_check=LBA:COUNT,... (sectors of the card) reads these ranges at the start, prints their CRC-32 and the speed, and prints the
 * disks that macOS finds on the card. It is for a comparison with another system and writes nothing.
 *
 * All controller state belongs to g_ctl.lock. Nothing here runs in interrupt context.
 *
 * The disk service (the subclass of IOBlockStorageDevice, its registration and the test of the root device) is after
 * Malum's drivers/bcm2712/sdhci_bcm2712.cpp (cam396, MIT) and the ROCK 5B port's rk3588_dwmmc.cpp (pull request 57 of
 * Project Malum) by Sven Guenther (0x6e3078, MIT). */

#include <stddef.h>
#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_disk_use.hpp"
#include "mt6893_msdc_proto.hpp"
#include "mt6893_sd_power.hpp"
#include "mt6893_write_window.hpp"
#include "partition_map.hpp"
#include "sd_csd.hpp"
#include "sd_cid.hpp"
#include "storage_props.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_msdc {
namespace {

using sd::decode_csd_blocks;
using sd::r2_to_sdhci;

constexpr const char *kClassName = "MalumMt6893MSDC";
constexpr uint32_t kInstanceSize = 0x200u;
static_assert(kInstanceSize >= kpi::kSizeIOBlockStorageDevice);
constexpr size_t kBounceBytes = static_cast<size_t>(kMaxChunkBlocks) * kBlockSize;
constexpr uint32_t kIdentifyHz = 400000u;
constexpr uint32_t kDefaultSpeedHz = 25000000u;
constexpr uint32_t kHighSpeedHz = 50000000u;
constexpr uint32_t kDdr50Hz = 50000000u;
constexpr uint32_t kSdr104Hz = 200000000u;
constexpr uint32_t kSdr104Errors = 4u; /* failed tries, even if a repeat worked: then no more SDR104 */
constexpr uint32_t kErrorSpan = 4096u; /* among so many transfers */
constexpr uint32_t kProbeBlocks = 34u; /* protective MBR, GPT header and its 32-block table */
constexpr uint32_t kReadyTimeoutUs = 250000u;
constexpr uint32_t kCommandTimeoutUs = 200000u;
constexpr uint32_t kBusyTimeoutUs = 3000000u; /* SD allows 500 ms after a write; some cards take longer */
constexpr uint32_t kReadTimeoutUs = 2000000u;
constexpr uint32_t kWriteTimeoutUs = 5000000u; /* more than the controller's own */
constexpr uint32_t kWriteTimeoutUnits =
    130u; /* the controller's own for one block: 2.8 s at 48 and, times 4, 192 MHz */
constexpr uint32_t kDataTimeoutUnits = 40u; /* the controller's own timeout: 0.9 s at 48 MHz */
constexpr uint32_t kTransferAttempts = 3u;
constexpr uint32_t kOcr1v8 = 1u << 24; /* ACMD41: 1.8 V signalling, asked for and accepted */

enum class Mode : uint8_t { HighSpeed, Ddr50, Sdr104 };

struct Controller {
    MmioRegion regs;
    MmioRegion top;
    IOLock *lock;
    IOService *svc;
    platform::DeviceDmaRegion bounce;
    platform::DeviceDmaRegion descriptors;
    uint8_t *bounce_va;
    DescriptorSet *descriptors_va;

    uint64_t block_count;
    uint32_t source_hz;
    uint32_t card_clock_hz;
    uint32_t rca;
    uint32_t cid[4];
    bool ddr;
    Mode mode;            /* what the card is set up for */
    uint32_t errors;      /* failed tries of transfers since then */
    uint8_t nap;          /* only its address counts */
    uint32_t last_events; /* MSDC_INT bits of the last command or transfer */
    uint32_t last_status; /* its R1 response */
    bool dma_stuck;
    bool block_addressed;
    WriteWindow window; /* these two are set once at the start */
    Disk disk;
    bool write_failed; /* the card did not recover from a failed write: no more of them */
    bool after_cmd55;
    uint32_t transfers, first_error; /* their number, and what it was at the first of `errors` */
    bool csd_v2;
    uint32_t refused_writes;
    bool takes_count; /* the card knows CMD23 */
    bool use_count;   /* announce the length of a write with CMD23 instead of ending it with CMD12 */
    struct {
        uint64_t data_us, stop_us, store_us;
    } spent;         /* on writes, for the speed test */
    DiskUse use;     /* under the lock */
    bool closing;    /* quiesce(): no new requests */
    uint32_t active; /* requests that are past the check of `closing` */
    bool publish_deferred;
    bool has_apfs;
    sd::CardIdentity ident;
};

Controller g_ctl{};
CustomMetaClass g_meta{};
uint64_t *g_vptr = nullptr;

bool can_write() noexcept {
    return g_ctl.window.open && !g_ctl.write_failed && !g_ctl.dma_stuck &&
           !__atomic_load_n(&g_ctl.closing, __ATOMIC_SEQ_CST);
}

void set_bits(uint32_t reg, uint32_t bits) noexcept {
    g_ctl.regs.wr32(reg, g_ctl.regs.rd32(reg) | bits);
}
void clear_bits(uint32_t reg, uint32_t bits) noexcept {
    g_ctl.regs.wr32(reg, g_ctl.regs.rd32(reg) & ~bits);
}

bool wait_clear(uint32_t reg, uint32_t bits, uint32_t timeout_us) noexcept {
    return platform::wait_us_until(timeout_us, 2u, [=] { return (g_ctl.regs.rd32(reg) & bits) == 0u; });
}

bool wait_set(uint32_t reg, uint32_t bits, uint32_t timeout_us) noexcept {
    return platform::wait_us_until(timeout_us, 2u, [=] { return (g_ctl.regs.rd32(reg) & bits) == bits; });
}

/* Sleep without IOSleep's whole milliseconds. */
void nap_us(uint32_t us) noexcept {
    uint64_t now = 0u, delta = 0u;
    kpi_clock_get_uptime(&now);
    kpi_nanoseconds_to_absolutetime(static_cast<uint64_t>(us) * 1000u, &delta);
    if (kpi_assert_wait_deadline(&g_ctl.nap, kThreadUnint, now + delta) == kThreadWaiting)
        (void)kpi_thread_block(nullptr);
}

/* Between two looks at something that should take `expected_us`. The kernel may wake a thread late, by an eighth of the time
 * it slept, so sleep in ever shorter pieces and spin at the end. Long after that, stop using so much CPU. */
void pause_until(uint64_t elapsed, uint32_t expected_us) noexcept {
    if (elapsed + 100u < expected_us)
        nap_us(static_cast<uint32_t>(expected_us - elapsed) * 3u / 4u);
    else if (elapsed < expected_us + 300u)
        udelay(5u);
    else if (elapsed < expected_us + 20000u)
        nap_us(100u);
    else
        kpi_IOSleep(1u);
}

bool wait_events(uint32_t events, uint32_t timeout_us, uint32_t expected_us) noexcept {
    const uint64_t start = now_usec();
    for (;;) {
        const uint64_t elapsed = now_usec() - start; /* before the look: a late wake-up is no timeout */
        g_ctl.last_events = g_ctl.regs.rd32(kRegInt);
        if ((g_ctl.last_events & events) != 0u) return true;
        if (elapsed >= timeout_us) return false;
        pause_until(elapsed, expected_us);
    }
}

bool card_busy() noexcept { /* it holds DAT0 low */
    return (g_ctl.regs.rd32(kRegPs) & kPsDat0) == 0u;
}

bool wait_card_idle() noexcept {
    const uint64_t start = now_usec();
    for (;;) {
        const uint64_t elapsed = now_usec() - start;
        if (!card_busy()) return true;
        if (elapsed >= kBusyTimeoutUs) return false;
        pause_until(elapsed, 0u);
    }
}

bool reset_controller() noexcept {
    set_bits(kRegCfg, kCfgReset);
    bool ok = wait_clear(kRegCfg, kCfgReset, 20000u);
    set_bits(kRegFifoCs, kFifoClear);
    ok = wait_clear(kRegFifoCs, kFifoClear, 20000u) && ok;
    g_ctl.regs.wr32(kRegInt, g_ctl.regs.rd32(kRegInt));
    return ok;
}

void set_delays(uint32_t data, uint32_t answers) noexcept {
    g_ctl.top.wr32(kTopControl, top_control(data));
    g_ctl.top.wr32(kTopCmd, top_cmd(answers));
}
void set_delay(uint32_t delay) noexcept {
    set_delays(delay, delay);
}

bool run_card_clock() noexcept {
    if (!wait_set(kRegCfg, kCfgClockStable, 20000u)) {
        klog("[MT6893-SD] the card clock did not settle (cfg %#x)\n", g_ctl.regs.rd32(kRegCfg));
        return false;
    }
    set_bits(kRegCfg, kCfgClockOn);
    return true;
}

/* `mode`: 0, or for a card that has been switched to it kCfgModeDdr, always at source / 4, or kCfgModeFull. */
bool set_card_clock(uint32_t max_hz, uint32_t mode = 0u) noexcept {
    const uint32_t div = mode != 0u ? 0u : clock_div(g_ctl.source_hz, max_hz);
    const uint32_t hz = mode == kCfgModeDdr    ? g_ctl.source_hz / 4u
                        : mode == kCfgModeFull ? g_ctl.source_hz
                                               : card_hz(g_ctl.source_hz, div);
    if (mode != 0u && hz > max_hz) return false;
    clear_bits(kRegCfg, kCfgClockOn);
    mt6893_sd::gate_source(false);
    g_ctl.regs.wr32(kRegCfg, cfg_with_div(g_ctl.regs.rd32(kRegCfg), div) | mode);
    mt6893_sd::gate_source(true);
    /* The controller counts its timeouts in card clocks. Untouched unless SDR104 is or was in use. */
    const uint32_t times = mode == kCfgModeFull ? 4u : 1u, old = g_ctl.regs.rd32(kRegSdcCfg);
    const uint32_t wanted = (old & ~(kSdcDataTimeoutMask | kSdcWriteTimeoutMask)) |
                            (kDataTimeoutUnits * times << kSdcDataTimeoutShift) |
                            (kWriteTimeoutUnits * times << kSdcWriteTimeoutShift);
    if (wanted != old) g_ctl.regs.wr32(kRegSdcCfg, wanted);
    if (!run_card_clock()) return false;
    g_ctl.card_clock_hz = hz;
    g_ctl.ddr = mode == kCfgModeDdr;
    return true;
}

/* Every register this driver depends on gets a known value; nothing is taken over from Linux. */
bool init_controller() noexcept {
    MmioRegion &r = g_ctl.regs;
    klog("[MT6893-SD] from Linux: cfg %#x sdc_cfg %#x iocon %#x patch %#x %#x %#x top %#x %#x\n",
         r.rd32(kRegCfg), r.rd32(kRegSdcCfg), r.rd32(kRegIocon), r.rd32(kRegPatch0), r.rd32(kRegPatch1),
         r.rd32(kRegPatch2), g_ctl.top.rd32(kTopControl), g_ctl.top.rd32(kTopCmd));
    r.wr32(kRegIntEn, 0u);
    if ((r.rd32(kRegDmaCfg) & kDmaActive) != 0u) {
        set_bits(kRegDmaCtrl, kDmaStop);
        (void)wait_clear(kRegDmaCfg, kDmaActive, 20000u);
    }
    r.wr32(kRegCfg, (r.rd32(kRegCfg) | kCfgSdMode) & ~(kCfgPio | kCfgClockOn));
    if (!reset_controller()) {
        klog("[MT6893-SD] controller reset timed out (cfg %#x)\n", r.rd32(kRegCfg));
        mt6893_sd::log_clocks("now");
        return false;
    }
    clear_bits(kRegPs, kPsCardDetectEn);
    r.wr32(kRegIocon, 0u); /* sample on the rising edge */
    r.wr32(kRegPatch0, kPatch0);
    r.wr32(kRegPatch1, patch1((r.rd32(kRegEmmc50Cfg2) & kEmmc50AxiLenMask) == 0u));
    r.wr32(kRegPatch2, patch2(r.rd32(kRegPatch2)));
    clear_bits(kRegFifoCfg, kFifoCfgValidSel);
    set_bits(kRegEmmc50Cfg0, kEmmc50CrcStatusSel);
    clear_bits(kRegAdvCfg0, kAdvDat1IrqTrigger);
    set_delay(0u);
    const uint32_t cfg = r.rd32(kRegSdcCfg) & ~(kSdcInsertWakeup | kSdcSdio | kSdcWidthMask |
                                                kSdcWriteTimeoutMask | (0xFFu << kSdcDataTimeoutShift));
    r.wr32(kRegSdcCfg,
           cfg | (kDataTimeoutUnits << kSdcDataTimeoutShift) | (kWriteTimeoutUnits << kSdcWriteTimeoutShift));
    return true;
}

bool issue(uint32_t raw, uint32_t arg, bool uses_data_line) noexcept {
    MmioRegion &r = g_ctl.regs;
    g_ctl.last_events = 0u;
    g_ctl.last_status = 0u;
    if (!wait_clear(kRegSdcSts, uses_data_line ? kStsCmdBusy | kStsDataBusy : kStsCmdBusy, kReadyTimeoutUs))
        return false;
    if ((r.rd32(kRegFifoCs) & kFifoCounts) != 0u && !reset_controller()) return false;
    r.wr32(kRegInt, r.rd32(kRegInt));
    r.wr32(kRegSdcArg, arg);
    const bool app = g_ctl.after_cmd55;
    g_ctl.after_cmd55 = false;
    /* The only place that starts a command. What counts is what the controller now holds. */
    const uint32_t sent_arg = r.rd32(kRegSdcArg), sent_blocks = r.rd32(kRegBlkNum);
    if (sent_arg != arg ||
        (!command_allowed(raw, sent_arg, sent_blocks, app, g_ctl.block_addressed, g_ctl.window) &&
         !(g_ctl.mode == Mode::Sdr104 && chooses_sdr104(raw, sent_arg, sent_blocks, app)))) {
        klog("[MT6893-SD] BUG: command %#x argument %#x blocks %u not sent\n", raw, sent_arg, sent_blocks);
        return false;
    }
    r.wr32(kRegSdcCmd, raw);
    const bool busy = ((raw >> 7) & 7u) == static_cast<uint32_t>(RespType::R1b);
    if (!wait_events(kIntCmdReady | kIntCmdErrors, busy ? kBusyTimeoutUs : kCommandTimeoutUs, 0u))
        return false;
    r.wr32(kRegInt, g_ctl.last_events & (kIntCmdReady | kIntCmdErrors));
    g_ctl.last_status = r.rd32(kRegResp0);
    if ((g_ctl.last_events & kIntCmdErrors) != 0u) return false;
    g_ctl.after_cmd55 = (raw & 63u) == 55u;
    return true;
}

bool command(uint8_t index, uint32_t arg, RespType resp, uint32_t *out = nullptr) noexcept {
    const bool busy = resp == RespType::R1b;
    if (!issue(encode_cmd(index, resp), arg, busy && index != 12u)) {
        (void)reset_controller();
        return false;
    }
    if (out) {
        const uint32_t words = resp == RespType::R2 ? 4u : 1u;
        for (uint32_t i = 0u; i < words; ++i)
            out[i] = g_ctl.regs.rd32(kRegResp0 + i * 4u);
    }
    return !busy || wait_card_idle();
}

bool app_command(uint8_t index, uint32_t arg, RespType resp, uint32_t *out = nullptr) noexcept {
    return command(55u, g_ctl.rca << 16, RespType::R1) && command(index, arg, resp, out);
}

bool stop_dma() noexcept {
    set_bits(kRegDmaCtrl, kDmaStop);
    return wait_clear(kRegDmaCtrl, kDmaStop, 20000u) && wait_clear(kRegDmaCfg, kDmaActive, 20000u);
}

/* One data command through the bounce buffer. The buffer holds the data on return (read) or on entry (write).
 * A multi-block command still needs its CMD12. */
bool data_command(uint8_t index, uint32_t arg, bool write, uint32_t block_bytes, uint32_t blocks) noexcept {
    MmioRegion &r = g_ctl.regs;
    const uint32_t raw = encode_data_cmd(index, write, block_bytes, blocks);
    const uint32_t bytes = block_bytes * blocks;
    if (raw == 0u ||
        !build_descriptors(*g_ctl.descriptors_va, g_ctl.descriptors.phys, g_ctl.bounce.phys, bytes))
        return false;
    cpu_cache_clean_inv(g_ctl.descriptors_va, sizeof(DescriptorSet));
    cpu_cache_clean_inv(g_ctl.bounce_va, bytes);

    clear_bits(kRegCfg, kCfgPio);
    r.wr32(kRegBlkNum, blocks);
    if (!issue(raw, arg, true) || (g_ctl.last_status & kR1Errors) != 0u) {
        (void)reset_controller();
        return false;
    }
    set_bits(kRegDmaCfg, kDmaChecksumEn);
    r.wr32(kRegDmaCtrl, (r.rd32(kRegDmaCtrl) & ~(kDmaBurstMask | kDmaStart | kDmaStop)) | kDmaBurst64 |
                            kDmaDescriptorMode);
    r.wr32(kRegDmaSaHigh, (r.rd32(kRegDmaSaHigh) & ~0xFu) | address_high(g_ctl.descriptors.phys));
    r.wr32(kRegDmaSa, address_low(g_ctl.descriptors.phys));
    set_bits(kRegDmaCtrl, kDmaStart);

    const bool four = (r.rd32(kRegSdcCfg) & kSdcWidthMask) == kSdcWidth4;
    const bool ended = wait_events(
        kIntXferDone | kIntDataErrors, write ? kWriteTimeoutUs : kReadTimeoutUs,
        bus_us(bytes, g_ctl.card_clock_hz, four ? 4u : 1u, g_ctl.ddr && block_bytes == kBlockSize));
    const uint32_t events = g_ctl.last_events;
    const bool stopped = stop_dma();
    r.wr32(kRegInt, events);
    if (!ended || !stopped || (events & kIntDataErrors) != 0u) {
        const bool reset = reset_controller();
        if (!stopped && (!reset || !wait_clear(kRegDmaCfg, kDmaActive, 20000u))) {
            /* It could still write to the bounce buffer, so no later transfer can be trusted. */
            klog("[MT6893-SD] DMA cannot be stopped (cfg %#x): no more transfers\n", r.rd32(kRegDmaCfg));
            g_ctl.dma_stuck = true;
        }
        g_ctl.last_events = events;
        return false;
    }
    if (!write) cpu_cache_clean_inv(g_ctl.bounce_va, bytes); /* drop lines fetched while the DMA ran */
    return true;
}

bool boot_flag(const char *name, bool fallback) noexcept {
    int value = 0;
    return kpi_PE_parse_boot_argn(name, &value, sizeof(value)) ? value != 0 : fallback;
}

bool card_status(uint32_t &status) noexcept {
    return command(13u, g_ctl.rca << 16, RespType::R1, &status);
}

/* Wait until the card has stored all it was sent. False if it reports an error on the way: reading the status clears
 * the error bits, so the first one counts. */
bool finish_write() noexcept {
    const uint64_t deadline = now_usec() + kBusyTimeoutUs;
    do {
        uint32_t status = 0u;
        if (!wait_card_idle() || !card_status(status) || (status & kR1Errors) != 0u) return false;
        if (r1_write_finished(status)) return true;
        if (r1_state(status) != kR1StateProgram && r1_state(status) != kR1StateTran) return false;
        udelay(100u);
    } while (now_usec() < deadline);
    return false;
}

/* After a failure: end what the card is still doing and wait until it takes commands again. */
bool settle_card() noexcept {
    const uint64_t deadline = now_usec() + kBusyTimeoutUs;
    do {
        uint32_t status = 0u;
        if (!wait_card_idle()) return false;
        if (card_status(status)) {
            const uint32_t state = r1_state(status);
            if (r1_write_finished(status)) return true;
            if (state == kR1StateData || state == kR1StateReceive)
                (void)command(12u, 0u, RespType::R1b);
            else if (state != kR1StateProgram && state != kR1StateTran)
                return false; /* deselected or reset: not the card that was set up */
        }
        kpi_IOSleep(1u);
    } while (now_usec() < deadline);
    return false;
}

bool transfer_once(uint32_t address, uint32_t blocks, bool write) noexcept {
    const bool multi = blocks > 1u;
    const uint8_t index = write ? (multi ? 25u : 24u) : (multi ? 18u : 17u);
    const bool counted = write && multi && g_ctl.use_count;
    uint32_t status = 0u;
    if (counted && (!command(23u, blocks, RespType::R1, &status) || (status & kR1Errors) != 0u)) return false;
    const uint64_t start = now_usec();
    if (!data_command(index, address, write, kBlockSize, blocks)) return false;
    const uint64_t sent = now_usec();
    if (multi && !counted) {
        if (!command(12u, 0u, write ? RespType::R1b : RespType::R1, &status)) return false;
        /* Not for reads: a card may report the block after its last one, which it fetched in advance. */
        if (write && (status & kR1Errors) != 0u) return false;
    }
    if (!write) return true;
    const uint64_t stopped = now_usec();
    const bool ok = finish_write();
    g_ctl.spent.data_us += sent - start;
    g_ctl.spent.stop_us += stopped - sent;
    g_ctl.spent.store_us += now_usec() - stopped;
    return ok;
}

/* Errors that lie far apart do not add up. */
void note_error() noexcept {
    if (g_ctl.errors == 0u || g_ctl.transfers - g_ctl.first_error > kErrorSpan) {
        g_ctl.errors = 0u;
        g_ctl.first_error = g_ctl.transfers;
    }
    ++g_ctl.errors;
}

/* Repeating a write of the same data to the same blocks is safe: the bounce buffer still holds it. */
bool transfer_blocks(uint64_t lba, uint32_t blocks, bool write) noexcept {
    if (blocks == 0u || blocks > kMaxChunkBlocks) return false;
    if (write && (!can_write() || !g_ctl.window.allows(lba, blocks))) return false;
    ++g_ctl.transfers;
    const uint64_t address = g_ctl.block_addressed ? lba : lba * kBlockSize;
    if (lba >= g_ctl.block_count || blocks > g_ctl.block_count - lba || address > UINT32_MAX) return false;
    for (uint32_t attempt = 0u; attempt < kTransferAttempts && !g_ctl.dma_stuck; ++attempt) {
        if (transfer_once(static_cast<uint32_t>(address), blocks, write)) return true;
        note_error();
        klog("[MT6893-SD] %s of %u blocks at %llu failed: events %#x status %#x (attempt %u)\n",
             write ? "write" : "read", blocks, lba, g_ctl.last_events, g_ctl.last_status, attempt + 1u);
        if (!settle_card()) {
            klog("[MT6893-SD] the card does not come back (status %#x)%s\n", g_ctl.last_status,
                 write ? ": no more writes" : "");
            g_ctl.write_failed = g_ctl.write_failed || write;
            return false;
        }
    }
    return false;
}

uint64_t bounce_hash(uint32_t blocks) noexcept {
    const auto *words = reinterpret_cast<const uint64_t *>(g_ctl.bounce_va);
    uint64_t hash = 0xCBF29CE484222325ULL; /* FNV-1a, on words */
    for (uint32_t i = 0u; i < blocks * (kBlockSize / 8u); ++i) {
        hash = (hash ^ words[i]) * 0x100000001B3ULL;
        hash ^= hash >> 32;
    }
    return hash;
}

/* Read the partition table twice and compare: the bus must work and give the same data. */
bool probe_read(uint32_t blocks) noexcept {
    if (!transfer_blocks(0u, blocks, false)) return false;
    const uint64_t first = bounce_hash(blocks);
    if (!transfer_blocks(0u, blocks, false)) return false;
    return first == bounce_hash(blocks);
}

/* The card has said that it can signal at 1.8 V. After CMD11 it holds the lines low until it sees the clock again, at
 * the new voltage. Once CMD11 is out, any failure needs a power cycle. */
bool switch_to_1v8() noexcept {
    uint32_t status = 0u;
    if (!command(11u, 0u, RespType::R1, &status) || (status & kR1Errors) != 0u) return false;
    kpi_IOSleep(1u);
    if (!card_busy()) return false;
    clear_bits(kRegCfg, kCfgClockOn);
    if (!mt6893_sd::signal_1v8()) return false;
    kpi_IOSleep(10u); /* at least 5 */
    if (!run_card_clock()) return false;
    kpi_IOSleep(2u); /* at least 1 */
    return !card_busy();
}

/* `at_1v8`: in, ask for 1.8 V signalling; out, whether it is on. */
bool identify_card(bool &at_1v8) noexcept {
    const bool ask = at_1v8;
    at_1v8 = false;
    bool version2 = false;
    for (uint32_t attempt = 0u; attempt < 3u && !version2; ++attempt) {
        (void)command(0u, 0u, RespType::None);
        udelay(1000u);
        uint32_t echo = 0u;
        version2 = command(8u, 0x1AAu, RespType::R1, &echo) && (echo & 0xFFFu) == 0x1AAu;
    }
    /* 2.7 to 3.6 V, high capacity if CMD8 was answered; and 1.8 V signalling if wanted */
    const uint32_t arg = (version2 ? 1u << 30 : 0u) | (version2 && ask ? kOcr1v8 : 0u) | 0x00FF8000u;
    const uint64_t deadline = now_usec() + 1500000u;
    uint32_t ocr = 0u;
    for (;;) {
        if (!app_command(41u, arg, RespType::R3, &ocr)) {
            klog("[MT6893-SD] no answer from an SD card (CMD8 %s, events %#x)\n", version2 ? "ok" : "failed",
                 g_ctl.last_events);
            return false;
        }
        if ((ocr >> 31) != 0u) break;
        if (now_usec() >= deadline) {
            klog("[MT6893-SD] the card did not become ready (OCR %#x)\n", ocr);
            return false;
        }
        kpi_IOSleep(5u);
    }
    g_ctl.block_addressed = (ocr & (1u << 30)) != 0u;
    if (ask && (ocr & kOcr1v8) != 0u) {
        if (!switch_to_1v8()) {
            klog("[MT6893-SD] the switch to 1.8 V failed (events %#x status %#x)\n", g_ctl.last_events,
                 g_ctl.last_status);
            return false;
        }
        at_1v8 = true;
    }

    uint32_t csd[4] = {}, rca = 0u;
    if (!command(2u, 0u, RespType::R2, g_ctl.cid) || !command(3u, 0u, RespType::R1, &rca)) return false;
    g_ctl.rca = rca >> 16;
    if (g_ctl.rca == 0u || !command(9u, g_ctl.rca << 16, RespType::R2, csd)) return false;
    uint32_t cid_sdhci[4] = {};
    r2_to_sdhci(g_ctl.cid, cid_sdhci);
    g_ctl.ident = sd::decode_sdhci_cid(cid_sdhci, g_ctl.block_addressed);
    if (!g_ctl.ident.valid) {
        sd::detail::copy_str(g_ctl.ident.vendor, sizeof(g_ctl.ident.vendor), "Generic");
        sd::detail::copy_str(g_ctl.ident.product, sizeof(g_ctl.ident.product), "microSD");
    }
    g_ctl.block_count = decode_csd_blocks(csd);
    g_ctl.csd_v2 = (csd[3] >> 30) == 1u;
    if (g_ctl.block_count == 0u) {
        klog("[MT6893-SD] unsupported CSD %#x %#x %#x %#x\n", csd[3], csd[2], csd[1], csd[0]);
        return false;
    }
    return command(7u, g_ctl.rca << 16, RespType::R1b) &&
           (g_ctl.block_addressed || command(16u, kBlockSize, RespType::R1));
}

/* A card that refuses, or whose answer got lost, is told to use one line, which the controller then keeps. */
bool use_four_lines() noexcept {
    uint32_t status = 0u;
    if (app_command(6u, 2u, RespType::R1, &status) && (status & kR1Errors) == 0u) {
        g_ctl.regs.wr32(kRegSdcCfg, (g_ctl.regs.rd32(kRegSdcCfg) & ~kSdcWidthMask) | kSdcWidth4);
        return true;
    }
    klog("[MT6893-SD] the card refused 4 data lines (events %#x status %#x), using 1\n", g_ctl.last_events,
         status);
    (void)app_command(6u, 0u, RespType::R1);
    return false;
}

/* One quiet read, of the first blocks of the card if not told otherwise, compared with what they are. */
bool sample(uint32_t blocks, uint64_t expected, uint32_t address = 0u) noexcept {
    return transfer_once(address, blocks, false) && bounce_hash(blocks) == expected;
}

/* CMD6: byte 13 of the answer says which functions 0 to 7 of group 1 the card has, the low half of byte 16 which one is
 * selected. */
bool select_mode(uint32_t ask, uint32_t change, const char *name) noexcept {
    const uint32_t function = ask & 0xFu;
    if (!data_command(6u, ask, false, 64u, 1u) || (g_ctl.bounce_va[13] & (1u << function)) == 0u ||
        (g_ctl.bounce_va[16] & 0xFu) != function) {
        klog("[MT6893-SD] the card offers no %s\n", name);
        return false;
    }
    if (!data_command(6u, change, false, 64u, 1u) || (g_ctl.bounce_va[16] & 0xFu) != function) return false;
    udelay(100u);
    return true;
}

/* A card in SDR104 works at any clock up to its limit. Slowly, end what it is still doing. */
bool calm_sdr104() noexcept {
    if (g_ctl.dma_stuck) return false;
    set_delay(0u);
    return set_card_clock(kDefaultSpeedHz) && reset_controller() && settle_card();
}

/* The card is at 1.8 V, with 4 data lines, at 25 MHz. Clock, drive strength and the search for the delays are those of
 * the write test that passed on the handheld on 2026-12-28, but the blocks that are read are others. The first delays do
 * not work there, so all are tried. */
bool use_sdr104() noexcept {
    const uint32_t blocks = kMaxChunkBlocks;
    if (!g_ctl.block_addressed || g_ctl.block_count < blocks) return false;
    /* Two different blocks for the search: the GPT's header and the start of its table. */
    uint64_t single[2] = {};
    for (uint32_t i = 0u; i < 2u; ++i) {
        if (!transfer_blocks(1u + i, 1u, false)) return false;
        single[i] = bounce_hash(1u);
    }
    /* And long reads from all over the card, as its start may be mostly zeros. */
    constexpr uint32_t kPlaces = 8u;
    const uint64_t stride = (g_ctl.block_count - blocks) / (kPlaces - 1u);
    uint64_t expected[kPlaces] = {};
    for (uint32_t i = 0u; i < kPlaces; ++i) {
        if (!transfer_blocks(stride * i, blocks, false)) return false;
        expected[i] = bounce_hash(blocks);
    }
    if (!select_mode(kAskForSdr104, kSwitchToSdr104, "SDR104")) return false;
    clear_bits(kRegCfg, kCfgClockOn);
    if (!mt6893_sd::drive_strongly(true) || !set_card_clock(kSdr104Hz, kCfgModeFull)) return false;

    uint32_t answers = 0u, reads = 0u;
    for (uint32_t at = 0u; at < kDelaySteps; ++at) {
        set_delay(at);
        uint32_t status = 0u;
        const bool answered = card_status(status) && card_status(status) && (status & kR1Errors) == 0u;
        if (answered) answers |= 1u << at;
        if (answered && sample(1u, single[0], 1u) && sample(1u, single[1], 2u))
            reads |= 1u << at;
        else if (!calm_sdr104() || !set_card_clock(kSdr104Hz, kCfgModeFull))
            return false;
    }
    uint32_t data = 0u, answer = 0u, data_steps = 0u, answer_steps = 0u;
    const bool data_ok = choose_delay(reads, data, data_steps),
               answers_ok = choose_delay(answers, answer, answer_steps);
    klog("[MT6893-SD] SDR104: answers %#010x, reads %#010x: delay %u and %u%s\n", answers, reads, answer,
         data, data_ok && answers_ok ? "" : ", not safe");
    if (!data_ok || !answers_ok) return false;
    set_delays(data, answer);
    for (uint32_t n = 0u; n < 2u * kPlaces; ++n)
        if (!sample(blocks, expected[n % kPlaces], static_cast<uint32_t>(stride * (n % kPlaces))))
            return false;
    return true;
}

/* The card is at 1.8 V, with 4 data lines, at 25 MHz. */
bool use_ddr50() noexcept {
    const uint32_t blocks =
        g_ctl.block_count < kMaxChunkBlocks ? static_cast<uint32_t>(g_ctl.block_count) : kMaxChunkBlocks;
    if (!probe_read(blocks)) return false;
    const uint64_t expected = bounce_hash(blocks);
    if (!select_mode(kAskForDdr50, kSwitchToDdr50, "DDR50") || !set_card_clock(kDdr50Hz, kCfgModeDdr))
        return false;

    uint32_t good = 0u, delay = 0u, steps = 0u;
    for (uint32_t at = 0u; at < kDelaySteps; ++at) {
        set_delay(at);
        if (sample(blocks, expected)) {
            good |= 1u << at;
            continue;
        }
        if ((good & 1u) == 0u) break; /* at 48 MHz the first step works, or something else is wrong */
        set_delay(0u);
        if (!settle_card()) return false;
    }
    if (!choose_delay(good, delay, steps)) {
        klog("[MT6893-SD] DDR50: no safe receive delay (map %#x)\n", good);
        return false;
    }
    set_delay(delay);
    for (uint32_t n = 0u; n < 8u; ++n)
        if (!sample(blocks, expected)) return false;
    klog("[MT6893-SD] DDR50: receive delay %u of a window of %u (map %#x)\n", delay, steps, good);
    return true;
}

/* 4 data lines and then SDR104, DDR50 or High Speed, each only if the card has it. */
bool speed_up(bool at_1v8) noexcept {
    if (!set_card_clock(kDefaultSpeedHz)) return false;
    bool wide = false, high_speed = false;
    uint32_t spec = 0u;
    if (command(55u, g_ctl.rca << 16, RespType::R1) && data_command(51u, 0u, false, 8u, 1u)) {
        spec = g_ctl.bounce_va[0] & 0xFu;
        wide = (g_ctl.bounce_va[1] & 0x04u) != 0u;
        g_ctl.takes_count = (g_ctl.bounce_va[3] & 0x02u) != 0u;
    }
    wide = wide && use_four_lines();
    if (at_1v8) {
        if (!wide || !(g_ctl.mode == Mode::Sdr104 ? use_sdr104() : use_ddr50())) return false;
    } else {
        g_ctl.mode = Mode::HighSpeed;
        /* CMD6 came with SD 1.10 (spec 1) */
        if (spec >= 1u && data_command(6u, kSwitchToHighSpeed, false, 64u, 1u))
            high_speed = (g_ctl.bounce_va[16] & 0xFu) == 1u;
        udelay(100u);
        if (high_speed && !set_card_clock(kHighSpeedHz)) return false;
    }

    const uint32_t blocks = g_ctl.block_count >= kProbeBlocks ? kProbeBlocks : 1u;
    if (!probe_read(blocks)) {
        if (at_1v8) return false;
        klog("[MT6893-SD] reads fail at %u Hz, trying half the clock\n", g_ctl.card_clock_hz);
        if (!set_card_clock(g_ctl.card_clock_hz / 2u) || !probe_read(blocks)) return false;
    }
    g_ctl.has_apfs =
        blocks == kProbeBlocks &&
        storage::gpt::prefix(g_ctl.bounce_va, blocks, [](const uint8_t *) { return false; }).hasApfs;
    klog("[MT6893-SD] ready: '%s' '%s', %llu MiB, %s bit, %s, %u Hz, APFS %s\n", g_ctl.ident.vendor,
         g_ctl.ident.product, g_ctl.block_count >> 11, wide ? "4" : "1",
         at_1v8       ? g_ctl.mode == Mode::Sdr104 ? "SDR104 at 1.8 V" : "DDR50 at 1.8 V"
         : high_speed ? "High Speed"
                      : "Default Speed",
         g_ctl.card_clock_hz, g_ctl.has_apfs ? "yes" : "no");
    return true;
}

/* From any state of the card to one that transfers data. Without the power cycle it must be in its power-on state. */
bool set_up_card(bool power, Mode mode) noexcept {
    clear_bits(kRegCfg, kCfgClockOn); /* off while the supplies change */
    if (!reset_controller()) return false;
    set_delay(0u);
    clear_bits(kRegSdcCfg, kSdcWidthMask);
    g_ctl.mode = mode;
    g_ctl.errors = 0u;
    if (!mt6893_sd::drive_strongly(false)) klog("[MT6893-SD] the pins keep their drive strength\n");
    g_ctl.rca = 0u;
    g_ctl.after_cmd55 = g_ctl.block_addressed = false;
    if (power && !mt6893_sd::power_cycle_card()) return false;
    if (!set_card_clock(kIdentifyHz)) return false;
    kpi_IOSleep(2u); /* more than the 74 clocks that a card needs before CMD0 */
    bool at_1v8 = mode != Mode::HighSpeed;
    if (identify_card(at_1v8) && speed_up(at_1v8)) return true;
    klog("[MT6893-SD] card setup failed (events %#x status %#x)\n", g_ctl.last_events, g_ctl.last_status);
    return false;
}

const char *mode_name(Mode mode) noexcept {
    return mode == Mode::Sdr104 ? "SDR104" : mode == Mode::Ddr50 ? "DDR50" : "High Speed";
}

/* What to use after a mode that failed */
Mode slower_mode(Mode mode) noexcept {
    return mode == Mode::Sdr104 && boot_flag("malum_sd_ddr", true) ? Mode::Ddr50 : Mode::HighSpeed;
}

/* A fast mode has stopped working while the card was in use: start it again in the next slower one that works. The bounce
 * buffer is overwritten. Only the same card may go on. Not once quiesce() has begun: nothing would use the card any more. */
bool fall_back() noexcept {
    if (g_ctl.mode == Mode::HighSpeed || g_ctl.dma_stuck ||
        __atomic_load_n(&g_ctl.closing, __ATOMIC_SEQ_CST) || !mt6893_sd::card_present())
        return false;
    const uint32_t cid[4] = {g_ctl.cid[0], g_ctl.cid[1], g_ctl.cid[2], g_ctl.cid[3]};
    const uint64_t blocks = g_ctl.block_count;
    const bool addressed = g_ctl.block_addressed;
    /* The card may still be storing what it got: let it end before its power goes. */
    if (g_ctl.mode == Mode::Sdr104) (void)calm_sdr104();
    bool started = false;
    for (Mode mode = g_ctl.mode; !started && mode != Mode::HighSpeed && !g_ctl.dma_stuck &&
                                 !__atomic_load_n(&g_ctl.closing, __ATOMIC_SEQ_CST);) {
        const Mode next = slower_mode(mode);
        klog("[MT6893-SD] %s fails: starting the card again in %s\n", mode_name(mode), mode_name(next));
        started = set_up_card(true, next);
        mode = next;
    }
    bool same = started && g_ctl.block_count == blocks && g_ctl.block_addressed == addressed;
    for (uint32_t i = 0u; i < 4u; ++i)
        same = same && g_ctl.cid[i] == cid[i];
    if (!same) {
        klog("[MT6893-SD] the card did not come back: no more transfers\n");
        g_ctl.block_count = 0u;
    }
    g_ctl.write_failed = !same;
    return same;
}

/* A read by the driver itself, once macOS is to use the card */
bool read_or_fall_back(uint64_t lba, uint32_t blocks) noexcept {
    while (!transfer_blocks(lba, blocks, false))
        if (!fall_back()) return false;
    return true;
}

/* For a flush. Every write was confirmed when it ended, so if a question or its answer got lost or damaged on the way,
 * ask again. An answer that tells of any other error counts. */
bool confirm_stored() noexcept {
    for (uint32_t attempt = 0u; attempt < kTransferAttempts; ++attempt) {
        g_ctl.last_events = g_ctl.last_status = 0u; /* a card that stays busy is not asked at all */
        if (finish_write()) return true;
        if ((g_ctl.last_events & kIntCmdErrors) == 0u && (g_ctl.last_status & kR1Errors) != kR1DamagedCommand)
            return false;
        note_error();
    }
    return fall_back() && finish_write();
}

bool start_card() noexcept {
    g_ctl.source_hz = mt6893_sd::start_clocks();
    if (g_ctl.source_hz == 0u || !mt6893_sd::pins_ready()) return false;
    if (!mt6893_sd::card_present()) {
        klog("[MT6893-SD] no card in the slot\n");
        return false;
    }
    if (!init_controller()) return false;
    const bool power = boot_flag("malum_sd_power", true);
    /* 1.8 V can only be left with a power cycle, so not without one */
    Mode mode = !power                                ? Mode::HighSpeed
                : boot_flag("malum_sd_sdr104", false) ? Mode::Sdr104
                                                      : slower_mode(Mode::Sdr104);
    while (mode != Mode::HighSpeed) {
        if (set_up_card(true, mode)) return true;
        if (g_ctl.dma_stuck) return false;
        const Mode next = slower_mode(mode);
        klog("[MT6893-SD] no %s, trying %s\n", mode_name(mode), mode_name(next));
        mode = next;
    }
    return set_up_card(power, Mode::HighSpeed);
}

/* IOBlockStorageDevice vtable callbacks */
const OSMetaClass *mc_getMetaClass(const void *) noexcept {
    return g_meta.as_meta();
}
OSObject *mc_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}
void dtor_noop(void *) noexcept {} /* the one instance lives as long as the kernel */

IOReturn blk_unsupported(void *) noexcept {
    return kIOReturnUnsupported;
}
IOReturn blk_doFormatMedia(void *, uint64_t) noexcept {
    return kIOReturnUnsupported;
}
IOReturn blk_unsupported_flag(void *, bool) noexcept {
    return kIOReturnUnsupported;
}
uint32_t blk_doGetFormatCapacities(const void *, uint64_t *capacities, uint32_t max_count) noexcept {
    if (capacities && max_count >= 1u) capacities[0] = g_ctl.disk.blocks * g_ctl.disk.block_bytes();
    return 1u;
}
/* Counts a request from the outside, so that quiesce() can wait for it. */
class Request {
  public:
    Request() noexcept {
        __atomic_add_fetch(&g_ctl.active, 1u, __ATOMIC_SEQ_CST);
        open_ = !__atomic_load_n(&g_ctl.closing, __ATOMIC_SEQ_CST);
    }
    ~Request() noexcept { __atomic_sub_fetch(&g_ctl.active, 1u, __ATOMIC_SEQ_CST); }
    Request(const Request &) = delete;
    Request &operator=(const Request &) = delete;
    bool open() const noexcept { return open_; }

  private:
    bool open_;
};

/* Writes complete only after the card has stored them, and its optional cache is never turned on. So this waits for a
 * running request, then asks the card whether it is really done. */
IOReturn blk_doSynchronizeCache(void *) noexcept {
    if (!g_ctl.window.open) return kIOReturnSuccess; /* nothing was ever written */
    if (!mt6893_sd::card_present()) return kIOReturnOffline;
    const Request request;
    if (!request.open()) return kIOReturnOffline;
    platform::ScopedIoLock guard(g_ctl.lock);
    if (g_ctl.dma_stuck || g_ctl.write_failed || !confirm_stored()) return kIOReturnIOError;
    return kIOReturnSuccess;
}
IOReturn blk_doSynchronize(void *self, uint64_t, uint64_t, uint32_t) noexcept {
    return blk_doSynchronizeCache(self);
}

char *blk_getVendorString(void *) noexcept {
    return g_ctl.ident.vendor;
}
char *blk_getProductString(void *) noexcept {
    return g_ctl.ident.product;
}
char *blk_getRevisionString(void *) noexcept {
    return g_ctl.ident.revision;
}
char *blk_getAdditionalInfo(void *) noexcept {
    static char s[] = "Project Malum MT6893 MSDC1";
    return s;
}

template <typename T> IOReturn report(T *out, T value) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = value;
    return kIOReturnSuccess;
}
IOReturn blk_reportBlockSize(void *, uint64_t *out) noexcept {
    return report<uint64_t>(out, g_ctl.disk.block_bytes());
}
IOReturn blk_reportMaxValidBlock(void *, uint64_t *out) noexcept {
    return report<uint64_t>(out, g_ctl.disk.blocks - 1u);
}
IOReturn blk_report_false(void *, bool *out) noexcept {
    return report(out, false);
}
IOReturn blk_reportWriteProtection(void *, bool *out) noexcept {
    return report(out, !g_ctl.window.open);
}
IOReturn blk_reportMediaState(void *, bool *present, bool *changed) noexcept {
    if (present) *present = mt6893_sd::card_present();
    if (changed) *changed = false;
    return kIOReturnSuccess;
}
IOReturn blk_reportPollRequirements(void *, bool *required, bool *expensive) noexcept {
    if (required) *required = false;
    if (expensive) *expensive = false;
    return kIOReturnSuccess;
}

/* With the lock held, at the end of a request. */
void note_use(bool write, uint64_t bytes, uint64_t arrived, uint64_t begun) noexcept {
    DiskUse &use = g_ctl.use;
    const uint64_t now = now_usec(), wait = now - arrived;
    const unsigned way = write ? 1u : 0u;
    use.bytes[way] += bytes;
    ++use.requests[way];
    use.wait_us[way] += wait;
    use.busy_us += now - begun;
    if (wait > use.longest_us) use.longest_us = wait;
}

/* `block` and `count` are in blocks of the disk that macOS sees, everything after to_card() is in sectors of the card. */
IOReturn blk_doAsyncReadWrite(void *, IOMemoryDescriptor *buffer, uint64_t block, uint64_t count,
                              IOStorageAttributes *, IOStorageCompletion *completion) noexcept {
    if (!buffer || !completion || !completion->action) return kIOReturnBadArgument;
    const IODirection dir = kpi_IOMemoryDescriptor_getDirection(buffer) & kIODirectionInOut;
    uint64_t sector = 0u, sectors = 0u;
    if (!g_ctl.disk.to_card(block, count, kpi_IOMemoryDescriptor_getLength(buffer), sector, sectors) ||
        (dir != kIODirectionIn && dir != kIODirectionOut))
        return kIOReturnBadArgument;
    const bool write = dir == kIODirectionOut;
    if (write && !g_ctl.window.allows(sector, sectors)) {
        const uint32_t n = __atomic_add_fetch(&g_ctl.refused_writes, 1u, __ATOMIC_RELAXED);
        if (n <= 16u || (n & (n - 1u)) == 0u) /* then only at powers of 2 */
            klog("[MT6893-SD] refused write %u: %llu sectors at %llu may not be written\n", n, sectors,
                 sector);
        return kIOReturnNotWritable; /* EROFS */
    }
    /* A card put in later was never selected, so it answers no command: it cannot be mistaken for this one. */
    if (!mt6893_sd::card_present()) return kIOReturnOffline;
    const Request request;
    if (!request.open()) return kIOReturnOffline;

    const uint64_t arrived = now_usec();
    const IOByteCount total = sectors * kBlockSize;
    IOByteCount done = 0u;
    {
        platform::ScopedIoLock guard(g_ctl.lock);
        const uint64_t begun = now_usec();
        while (done < total) {
            const IOByteCount left = total - done;
            const IOByteCount bytes = left < kBounceBytes ? left : kBounceBytes;
            const uint64_t at = sector + done / kBlockSize;
            /* A DMA that did not stop may still be sending the bounce buffer: leave it as it is. */
            if (g_ctl.dma_stuck || (write && !can_write())) break;
            if (!write && __atomic_load_n(&g_ctl.closing, __ATOMIC_SEQ_CST)) break;
            if (write && kpi_IOMemoryDescriptor_readBytes(buffer, done, g_ctl.bounce_va, bytes) != bytes)
                break;
            if (!transfer_blocks(at, static_cast<uint32_t>(bytes / kBlockSize), write)) {
                if (fall_back()) continue; /* this piece once more, with a buffer filled again */
                break;
            }
            if (!write && kpi_IOMemoryDescriptor_writeBytes(buffer, done, g_ctl.bounce_va, bytes) != bytes)
                break;
            done += bytes;
            /* This piece is done, so the buffer may go. */
            if (g_ctl.mode == Mode::Sdr104 && g_ctl.errors >= kSdr104Errors && !fall_back()) break;
        }
        note_use(write, done, arrived, begun);
    }
    complete_storage(completion, done == total ? kIOReturnSuccess : kIOReturnIOError, done);
    return kIOReturnSuccess;
}

void check_ranges() noexcept {
    const char *list = check_list(kpi_PE_boot_args());
    uint64_t lba = 0u, count = 0u;
    while (next_check(list, g_ctl.block_count, lba, count)) {
        platform::ScopedIoLock guard(g_ctl.lock);
        uint64_t us = 0u, done = 0u;
        uint32_t crc = 0u;
        while (done < count) {
            const uint64_t left = count - done;
            const uint32_t blocks = left < kMaxChunkBlocks ? static_cast<uint32_t>(left) : kMaxChunkBlocks;
            const uint64_t start = now_usec();
            if (!read_or_fall_back(lba + done, blocks)) break;
            us += now_usec() - start;
            crc = crc32(crc, g_ctl.bounce_va, static_cast<size_t>(blocks) * kBlockSize);
            done += blocks;
        }
        klog("[MT6893-SD] check %llu:%llu %s, CRC-32 %#010x, %llu us, %llu KB/s\n", lba, count,
             done == count ? "read" : "FAILED", crc, us, us ? done * kBlockSize * 1000u / us : 0u);
    }
}

/* Null and g_ctl.window, or why the card's GPT does not give one. */
const char *read_window(const Guid &wanted) noexcept {
    if (!g_ctl.block_addressed || !g_ctl.csd_v2) return "not an SDHC or SDXC card";
    constexpr size_t primary_bytes = static_cast<size_t>(kGptPrimaryBlocks) * kBlockSize;
    auto *primary = static_cast<uint8_t *>(kpi_IOMallocData(primary_bytes));
    if (!primary) return "out of memory";
    const char *why = "the card's GPT cannot be read";
    if (read_or_fall_back(0u, kGptPrimaryBlocks)) {
        mem_copy(primary, g_ctl.bounce_va, primary_bytes);
        if (read_or_fall_back(g_ctl.block_count - kGptBackupBlocks, kGptBackupBlocks))
            why = find_write_window(primary, g_ctl.bounce_va, g_ctl.block_count, wanted, g_ctl.window);
    }
    kpi_IOFreeData(primary, primary_bytes);
    return why;
}

/* Decide what macOS gets to see. False: nothing. */
bool choose_disk() noexcept {
    if (g_ctl.block_count == 0u) return false; /* lost since the start */
    Guid wanted = {};
    const DiskArg arg = disk_argument(kpi_PE_boot_args(), wanted);
    if (arg == DiskArg::None) {
        g_ctl.disk = {0u, g_ctl.block_count, 1u};
        klog("[MT6893-SD] showing the whole card, read only\n");
        return true;
    }
    const char *why = "malum_sd_read or malum_sd_write is not one partition GUID";
    if (arg != DiskArg::Invalid) {
        platform::ScopedIoLock guard(g_ctl.lock);
        why = arg == DiskArg::Write && !boot_flag("malum_sd_power", true)
                  ? "malum_sd_write needs the power cycle that malum_sd_power=0 skips"
                  : read_window(wanted);
        g_ctl.window.open = g_ctl.window.open && arg == DiskArg::Write;
        if (!why && (test_run_argument(kpi_PE_boot_args()) != 0u || boot_flag("malum_sd_write_speed", false)))
            return true; /* a scratch partition holds no disk */
        if (!why)
            why = read_or_fall_back(g_ctl.window.first, 2u * kNestedBlockSectors)
                      ? find_nested_disk(g_ctl.bounce_va, g_ctl.window, g_ctl.disk)
                      : "the partition cannot be read";
    }
    if (why) {
        g_ctl.window = {};
        klog("[MT6893-SD] no disk for macOS: %s\n", why);
        return false;
    }
    klog("[MT6893-SD] showing the disk in partition %u '%s': %llu blocks of %u bytes from sector %llu, %s\n",
         g_ctl.window.partition, g_ctl.window.name, g_ctl.disk.blocks, g_ctl.disk.block_bytes(),
         g_ctl.disk.offset, g_ctl.window.open ? "WRITABLE" : "read only");
    return true;
}

void fill_pattern(uint64_t lba, uint32_t blocks, uint32_t run) noexcept {
    auto *words = reinterpret_cast<uint64_t *>(g_ctl.bounce_va);
    for (uint32_t b = 0u; b < blocks; ++b)
        for (uint32_t i = 0u; i < 64u; ++i)
            *words++ = test_word(lba + b, run, i);
}

bool has_pattern(uint64_t lba, uint32_t blocks, uint32_t run) noexcept {
    const auto *words = reinterpret_cast<const uint64_t *>(g_ctl.bounce_va);
    uint64_t different = 0u;
    for (uint32_t b = 0u; b < blocks; ++b)
        for (uint32_t i = 0u; i < 64u; ++i)
            different |= *words++ ^ test_word(lba + b, run, i);
    return different == 0u;
}

/* A run whose data is on the card already would pass without a single write. */
bool run_is_new(uint32_t run) noexcept {
    const auto *words = reinterpret_cast<const uint64_t *>(g_ctl.bounce_va);
    for (uint32_t n = 0u; n < kTestRanges; ++n) {
        const Range r = test_range_at(g_ctl.window, n);
        for (uint64_t done = 0u; done < r.count; done += kMaxChunkBlocks) {
            const uint64_t left = r.count - done;
            const uint32_t blocks = left < kMaxChunkBlocks ? static_cast<uint32_t>(left) : kMaxChunkBlocks;
            if (!transfer_blocks(r.lba + done, blocks, false)) return false;
            for (uint32_t b = 0u; b < blocks; ++b)
                if (words[b * 64u] == kTestMark && words[b * 64u + 2u] == run) return false;
        }
    }
    return true;
}

/* Write the pattern to a range, wait for the card, read it back. */
bool test_range(uint64_t lba, uint64_t count, uint32_t run) noexcept {
    uint64_t us = 0u;
    const char *bad = nullptr;
    for (uint32_t pass = 0u; pass < 2u && !bad; ++pass) {
        for (uint64_t done = 0u; done < count && !bad;) {
            const uint64_t left = count - done;
            const uint32_t blocks = left < kMaxChunkBlocks ? static_cast<uint32_t>(left) : kMaxChunkBlocks;
            if (pass == 0u) {
                fill_pattern(lba + done, blocks, run);
                const uint64_t start = now_usec();
                if (!transfer_blocks(lba + done, blocks, true)) bad = "the write failed";
                us += now_usec() - start;
            } else {
                mem_zero(g_ctl.bounce_va, static_cast<size_t>(blocks) * kBlockSize);
                if (!transfer_blocks(lba + done, blocks, false))
                    bad = "the read failed";
                else if (!has_pattern(lba + done, blocks, run))
                    bad = "DIFFERENT DATA";
            }
            done += blocks;
        }
    }
    klog("[MT6893-SD] write test %llu:%llu %s, %llu us, %llu KB/s\n", lba, count, bad ? bad : "ok", us,
         us ? count * kBlockSize * 1000u / us : 0u);
    return !bad;
}

/* How many writes around the window would be let through. command_allowed() is asked about all of them first, and
 * nothing is tried if it accepts even one. Then they go through transfer_blocks(), which must stop them. The two are not
 * independent: both rely on WriteWindow::allows(). */
uint32_t count_accepted_outside(uint32_t run) noexcept {
    const WriteWindow &w = g_ctl.window;
    const uint64_t end = g_ctl.block_count;
    const Range outside[] = {{0u, 1u},           {1u, 1u},
                             {2u, 32u},          {w.first - 1u, 1u},
                             {w.first - 1u, 2u}, {w.first - 1u, 128u},
                             {w.last, 2u},       {w.last - 63u, 128u},
                             {w.last + 1u, 1u},  {end - 33u, 32u},
                             {end - 1u, 1u}};
    uint32_t accepted = 0u;
    for (const Range &r : outside) {
        const auto blocks = static_cast<uint32_t>(r.count);
        const uint32_t raw = encode_data_cmd(blocks > 1u ? 25u : 24u, true, kBlockSize, blocks);
        if (command_allowed(raw, static_cast<uint32_t>(r.lba), blocks, false, g_ctl.block_addressed, w))
            ++accepted;
    }
    if (accepted != 0u) return accepted;
    for (const Range &r : outside) {
        fill_pattern(r.lba, static_cast<uint32_t>(r.count), run);
        if (transfer_blocks(r.lba, static_cast<uint32_t>(r.count), true)) ++accepted;
    }
    return accepted;
}

void write_test(uint32_t run) noexcept {
    const WriteWindow &w = g_ctl.window;
    if (!is_scratch(w) || w.last - w.first < 65535u) {
        klog("[MT6893-SD] no write test: needs a write window of 32 MiB or more named %s\n", kScratchName);
        return;
    }
    platform::ScopedIoLock guard(g_ctl.lock);
    if (!run_is_new(run)) {
        klog("[MT6893-SD] no write test: the card cannot be read or holds run %u already, use another "
             "number\n",
             run);
        return;
    }
    const uint32_t accepted = count_accepted_outside(run);
    klog("[MT6893-SD] write test run %u: %u of 11 writes outside the window accepted\n", run, accepted);
    if (accepted != 0u) {
        klog("[MT6893-SD] write test FAILED\n");
        return;
    }
    bool ok = true;
    for (uint32_t n = 0u; n < kTestRanges && ok; ++n)
        ok = test_range(test_range_at(w, n).lba, test_range_at(w, n).count, run);
    klog("[MT6893-SD] write test run %u %s\n", run, ok && finish_write() ? "PASSED" : "FAILED");
}

/* What limits writing: 32 MiB in each way, in pieces of different sizes, over the start of the scratch partition. */
void write_speed_test() noexcept {
    const WriteWindow &w = g_ctl.window;
    constexpr uint32_t kTotal = 65536u;
    const uint64_t first = (w.first + 8191u) / 8192u * 8192u;
    if (!is_scratch(w) || !w.allows(first, kTotal + 8u)) {
        klog("[MT6893-SD] no speed test: needs a write window of 36 MiB or more named %s\n", kScratchName);
        return;
    }
    struct Way {
        uint32_t blocks, shift;
        bool counted;
    };
    constexpr Way ways[] = {{128u, 0u, false}, {512u, 0u, false}, {1024u, 0u, false}, {1024u, 4u, false},
                            {128u, 0u, true},  {512u, 0u, true},  {1024u, 0u, true}};
    platform::ScopedIoLock guard(g_ctl.lock);
    uint32_t run = 900000000u;
    for (const Way &way : ways) {
        ++run;
        if (way.counted && !g_ctl.takes_count) continue;
        g_ctl.spent = {};
        g_ctl.use_count = way.counted;
        uint64_t us = 0u, longest = 0u;
        const char *bad = nullptr;
        for (uint32_t done = 0u; done < kTotal && !bad; done += way.blocks) {
            fill_pattern(first + way.shift + done, way.blocks, run);
            const uint64_t start = now_usec();
            if (!transfer_blocks(first + way.shift + done, way.blocks, true)) bad = "the write failed";
            const uint64_t took = now_usec() - start;
            us += took;
            if (took > longest) longest = took;
        }
        g_ctl.use_count = false;
        const auto spent = g_ctl.spent;
        for (uint32_t done = 0u; done < kTotal && !bad; done += way.blocks) {
            mem_zero(g_ctl.bounce_va, static_cast<size_t>(way.blocks) * kBlockSize);
            if (!transfer_blocks(first + way.shift + done, way.blocks, false))
                bad = "the read failed";
            else if (!has_pattern(first + way.shift + done, way.blocks, run))
                bad = "DIFFERENT DATA";
        }
        const uint32_t pieces = kTotal / way.blocks;
        klog(
            "[MT6893-SD] write speed, %u blocks%s%s: %s, %llu KB/s, each: data %llu stop %llu store %llu us, "
            "longest %llu\n",
            way.blocks, way.counted ? ", CMD23" : "", way.shift ? ", not aligned" : "", bad ? bad : "ok",
            us ? static_cast<uint64_t>(kTotal) * kBlockSize * 1000u / us : 0u, spent.data_us / pieces,
            spent.stop_us / pieces, spent.store_us / pieces, longest);
        if (bad) return;
    }
}

/* Size of a disk by its BSD name, 0 if there is none. */
uint64_t media_bytes(const char *name) noexcept {
    OSDictionary *matching = kpi_IOBSDNameMatching(name, nullptr);
    if (!matching) return 0u;
    uint64_t bytes = 0u;
    if (void *iterator = kpi_IOService_getMatchingServices(matching)) {
        auto *object = static_cast<OSObject *>(iterator);
        if (const OSObject *found = kpi_OSMetaClassBase_metaCast(object, "OSCollectionIterator")) {
            if (OSObject *media = kpi_OSCollectionIterator_getNextObject(const_cast<OSObject *>(found))) {
                if (OSObject *size = kpi_IORegistryEntry_copyProperty(media, "Size")) {
                    if (const OSObject *number = kpi_OSMetaClassBase_metaCast(size, "OSNumber"))
                        bytes = kpi_OSNumber_unsigned64BitValue(number);
                    kpi_OSObject_release(size);
                }
            }
        }
        kpi_OSObject_release(object);
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(matching));
    return bytes;
}

/* The disks appear a moment after the registration, from another thread. */
void print_disks() noexcept {
    if (!check_list(kpi_PE_boot_args()) && g_ctl.disk.block_sectors == 1u) return;
    kpi_IOSleep(1000u);
    char name[] = "disk0s0";
    for (char unit = '0'; unit <= '3'; ++unit) {
        name[4] = unit;
        name[5] = '\0';
        if (const uint64_t bytes = media_bytes(name)) klog("[MT6893-SD] %s: %llu bytes\n", name, bytes);
        name[5] = 's';
        for (char slice = '1'; slice <= '4'; ++slice) {
            name[6] = slice;
            if (const uint64_t bytes = media_bytes(name)) klog("[MT6893-SD] %s: %llu bytes\n", name, bytes);
        }
    }
}

bool ensure_meta() noexcept {
    if (g_vptr) return true;
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok = g_meta.init(kClassName, &kpi_gMetaClass_IOBlockStorageDevice, kInstanceSize, mc_alloc);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok) return false;
    uint64_t *vptr = clone_vtable(kpi_vtable_IOBlockStorageDevice, kpi::kVtableSlotsIOBlockStorageDevice);
    if (!vptr) return false;
    set_vslot(vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(vptr, kpi::kSlotGetMetaClass, mc_getMetaClass);
    set_vslot(vptr, kpi::kSlotBlkDoEjectMedia, blk_unsupported);
    set_vslot(vptr, kpi::kSlotBlkDoFormatMedia, blk_doFormatMedia);
    set_vslot(vptr, kpi::kSlotBlkDoGetFormatCapacities, blk_doGetFormatCapacities);
    set_vslot(vptr, kpi::kSlotBlkDoLockUnlockMedia, blk_unsupported_flag);
    set_vslot(vptr, kpi::kSlotBlkDoSynchronizeCache, blk_doSynchronizeCache);
    set_vslot(vptr, kpi::kSlotBlkGetVendorString, blk_getVendorString);
    set_vslot(vptr, kpi::kSlotBlkGetProductString, blk_getProductString);
    set_vslot(vptr, kpi::kSlotBlkGetRevisionString, blk_getRevisionString);
    set_vslot(vptr, kpi::kSlotBlkGetAdditionalInfo, blk_getAdditionalInfo);
    set_vslot(vptr, kpi::kSlotBlkReportBlockSize, blk_reportBlockSize);
    set_vslot(vptr, kpi::kSlotBlkReportEjectability, blk_report_false);
    set_vslot(vptr, kpi::kSlotBlkReportLockability, blk_report_false);
    set_vslot(vptr, kpi::kSlotBlkReportMaxValidBlock, blk_reportMaxValidBlock);
    set_vslot(vptr, kpi::kSlotBlkReportMediaState, blk_reportMediaState);
    set_vslot(vptr, kpi::kSlotBlkReportPollRequirements, blk_reportPollRequirements);
    set_vslot(vptr, kpi::kSlotBlkReportRemovability, blk_report_false);
    set_vslot(vptr, kpi::kSlotBlkReportWriteProtection, blk_reportWriteProtection);
    set_vslot(vptr, kpi::kSlotBlkGetWriteCacheState, blk_report_false);
    set_vslot(vptr, kpi::kSlotBlkSetWriteCacheState, blk_unsupported_flag);
    set_vslot(vptr, kpi::kSlotBlkDoAsyncReadWrite, blk_doAsyncReadWrite);
    set_vslot(vptr, kpi::kSlotBlkDoSynchronize, blk_doSynchronize);
    g_vptr = vptr;
    return true;
}

/* boards/experimental/retroid-pocket-4-pro/boot/pack.py describes the slot only for the handheld. Elsewhere (QEMU) the driver's fixed addresses
 * belong to other devices or to none, and touching them can abort. */
#define MT6893_SD_NODE "/arm-io/mt6893-msdc1"
bool on_mt6893() noexcept {
    const IORegistryPlane *plane = kpi_IORegistryEntry_getPlane("IODeviceTree");
    IORegistryEntry *node =
        plane ? kpi_IORegistryEntry_fromPath(MT6893_SD_NODE, plane, nullptr, nullptr, nullptr) : nullptr;
    if (!node) return false;
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(node));
    return true;
}

/* rd=md0 and the like: the root is a RAM disk, so the card must not take part in the search for it. */
bool root_is_ram_disk() noexcept {
    char rd[24] = {};
    return kpi_PE_parse_boot_argn("rd", rd, sizeof(rd) - 1) && rd[0] == 'm' && rd[1] == 'd';
}

bool publish_block_device() noexcept {
    if (!ensure_meta()) {
        klog("[MT6893-SD] could not register the device class\n");
        return false;
    }
    void *obj = kpi_IOMallocData(kInstanceSize);
    if (!obj) return false;
    mem_zero(obj, kInstanceSize);
    kpi_IOBlockStorageDevice_ctor(obj, g_meta.as_meta());
    install_vptr(obj, g_vptr);
    kpi_OSMetaClass_instanceConstructed(g_meta.as_meta());
    if (!kpi_IOBlockStorageDevice_init(obj, nullptr)) {
        klog("[MT6893-SD] IOBlockStorageDevice::init failed\n");
        return false;
    }
    auto *svc = static_cast<IOService *>(obj);
    kpi_IORegistryEntry_setName(svc, kClassName, nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", kClassName);
    kpi_IORegistryEntry_setPropU64(svc, "IOMaximumByteCountRead", kBounceBytes, 64u);
    kpi_IORegistryEntry_setPropU64(svc, "IOMaximumByteCountWrite", kBounceBytes, 64u);
    kpi_IORegistryEntry_setPropU64(svc, "IOMaximumBlockCountRead", kMaxChunkBlocks / g_ctl.disk.block_sectors,
                                   64u);
    kpi_IORegistryEntry_setPropU64(svc, "IOMaximumBlockCountWrite",
                                   kMaxChunkBlocks / g_ctl.disk.block_sectors, 64u);
    storage_props::publish(svc, {g_ctl.ident.vendor, g_ctl.ident.product, g_ctl.ident.revision, nullptr,
                                 "Solid State", "Secure Digital", "Internal"});
    IOService *resources = kpi_IOService_getResourceService();
    if (!resources || !kpi_IOService_attach(svc, resources) || !kpi_IOService_start(svc, resources)) {
        klog("[MT6893-SD] could not attach to IOResources\n");
        return false;
    }
    g_ctl.svc = svc;
    const bool nested = g_ctl.disk.block_sectors != 1u;
    if ((nested || g_ctl.has_apfs) && !root_is_ram_disk()) {
        kpi_IOService_registerService(svc, 0u);
    } else {
        g_ctl.publish_deferred = true;
        klog("[MT6893-SD] the card is not the startup disk: registering it after the root is found\n");
    }
    return true;
}

bool allocate() noexcept {
    g_ctl.lock = kpi_IOLockAlloc();
    if (!g_ctl.lock || !g_ctl.bounce.alloc(kBounceBytes, kHostPageSize) ||
        !g_ctl.descriptors.alloc(kHostPageSize, kHostPageSize))
        return false;
    g_ctl.bounce_va = static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(g_ctl.bounce.desc));
    g_ctl.descriptors_va =
        static_cast<DescriptorSet *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(g_ctl.descriptors.desc));
    return g_ctl.bounce_va && g_ctl.descriptors_va;
}

} // namespace

bool register_service() noexcept {
    if (!on_mt6893()) {
        klog("[MT6893-SD] off: no " MT6893_SD_NODE " in the device tree\n");
        return false;
    }
    if (!boot_flag("malum_sd", true)) {
        klog("[MT6893-SD] off (malum_sd=0)\n");
        return false;
    }
    if (!allocate()) {
        klog("[MT6893-SD] out of memory\n");
        return false;
    }
    if (!g_ctl.regs.map(kMsdcPhys, kMsdcSize) || !g_ctl.top.map(kMsdcTopPhys, kMsdcSize)) {
        klog("[MT6893-SD] could not map the MSDC1 registers\n");
        return false;
    }
    {
        platform::ScopedIoLock guard(g_ctl.lock);
        if (!start_card()) return false;
    }
    check_ranges();
    if (!choose_disk()) return false;
    if (const uint32_t run = test_run_argument(kpi_PE_boot_args()); run != 0u) {
        write_test(run);
        g_ctl.window = {};
        return false;
    }
    if (boot_flag("malum_sd_write_speed", false)) {
        write_speed_test();
        g_ctl.window = {};
        return false;
    }
    return publish_block_device();
}

void root_device_resolved() noexcept {
    if (!g_ctl.publish_deferred) return;
    g_ctl.publish_deferred = false;
    kpi_IOService_registerService(g_ctl.svc, 0u);
    print_disks();
}

bool take_use(DiskUse &out) noexcept {
    if (!g_ctl.svc) return false;
    platform::ScopedIoLock guard(g_ctl.lock);
    out = g_ctl.use;
    g_ctl.use.longest_us = 0u;
    return true;
}

/* For the end of a halt or restart: refuse new requests and wait for the running one. Each piece of a write ends only
 * when the card has stored it, so nothing is under way after that. A request that is cut short fails; it is not
 * reported as done. */
bool quiesce(uint32_t wait_ms) noexcept {
    __atomic_store_n(&g_ctl.closing, true, __ATOMIC_SEQ_CST);
    for (uint32_t waited = 0u; __atomic_load_n(&g_ctl.active, __ATOMIC_SEQ_CST) != 0u; ++waited) {
        if (waited >= wait_ms) return false;
        kpi_IOSleep(1u);
    }
    return !g_ctl.dma_stuck;
}

} // namespace malum::mt6893_msdc

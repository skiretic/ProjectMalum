// SPDX-License-Identifier: MIT
/* mt6893_connsys_model.hpp's chip from the state without power: rails, power switches, bus gates, semaphores, the radio
 * chip behind its serial link, the Wi-Fi processor and its loader.
 *
 * Hardware facts: sources in drivers/experimental/mt6635/mt6893_radio_power.hpp and mt6893_wifi_start.hpp. */
#pragma once
#include "mt6893_pmic.hpp"
#include "mt6893_connsys_model.hpp"
#include "mt6893_wifi_start.hpp"

namespace model {
using namespace malum::mt6893_radio;

/* The radios' supplies in the power chip. The clear registers are 2 after the set registers. */
struct Rail {
    uint16_t control, state, enable_set, mode_set;
    uint16_t voltage, voltage_mask, voltage_code; /* 0: fixed */
};
inline constexpr Rail kVcn18 = {0x1C2E, 0x1C32, 0x1C36, 0x1C3C, 0, 0, 0};
inline constexpr Rail kVcn13 = {0x1C1C, 0x1C20, 0x1C24, 0x1C2A, 0x202E, 0x0F0F, 0x0400};
inline constexpr Rail kVcn33a = {0x1BE2, 0x1BE6, 0x1BEA, 0x1BF0, 0x1F98, 0x0F00, 0x0D00}; /* both radios */
inline constexpr Rail kVcn33b = {0x1C08, 0x1C0C, 0x1C10, 0x1C16, 0x1F9C, 0x0F00, 0x0D00}; /* Wi-Fi */
inline constexpr uint16_t kCommonBits = 0xF0, kRailABits = 0x60, kRailBBits = 0x40;
inline constexpr uint16_t kVs2Voltage = 0x18B4, kVs2Mask = 0x7F;
inline constexpr uint32_t kRadioChipId = 0x66358A11;

struct ColdChip : Chip {
    /* What a test may break. */
    bool pmic = true, power_good = true, bus_opens = true, bus_closes = true, id_good = true, radio_good = true;
    bool idle_loop = true, window_works = true, firmware_starts = true;
    uint8_t patch_status = 0, calibration_status = 0, firmware_status = 0;
    uint32_t calibration_magic = 0x556789AA;
    int stuck_semaphore = -1;
    uint64_t stuck_until = 0; /* 0: for good */
    int busy_semaphore = -1;  /* the firmware takes this one when it starts, for so long: */
    uint32_t busy_us = 0;
    unsigned fail_start = 0, fail_off = 0; /* the start that hangs; the one that cannot be switched off */

    bool voltage_sticks = true;
    int lost_writes = 0;    /* the power chip refuses this many */
    int dead_after = -1;    /* and all after this many */
    bool powers_down = true;
    bool rail_stays = false; /* VCN18 stays on although its switch is off */
    uint64_t rail_on_at[2] = {}; /* VCN18, VCN13 */
    uint64_t rail_off_at = 0, rested = 0; /* the last pause without power */
    std::map<uint16_t, uint16_t> pmic_regs;
    std::vector<uint8_t> firmware_memory = std::vector<uint8_t>(kFirmwareMemoryBytes);
    std::map<uint32_t, uint32_t> top;       /* registers of the radio chip */
    std::map<uint32_t, uint32_t> processor; /* what came through the window */
    std::vector<Region> expected;           /* what has to be in place when the firmware starts */
    std::vector<MemoryImage> roms;
    bool semaphore[32] = {};
    uint64_t released_at = 0, idle_at = 0, ready_at = 0, calibrated_at = 0;
    uint8_t calibration_sequence = 0;
    unsigned starts = 0, calibrations = 0;

    ColdChip() {
        regs.clear();
        for (auto *r : {&tx_chip, &rx_chip})
            for (auto &[at, index] : *r) index = 0;
        on = false;
        regs[kRailMode] = 1;
        regs[kBusSleepRx] = 4;
        regs[kBusSleepTx] = 3u << 13;
        regs[0x10006304] = 0x12;
        regs[0x10007018] = 0x200;
        regs[0x10005450] = 0x00002222; /* somebody else's pins */
        regs[0x10005460] = 0x30000000;
        pmic_regs[kVs2Voltage] = 0x35;
        pmic_regs[kVcn13.voltage] = 0x0407; /* as Linux leaves it with Bluetooth on: 1.37 V */
        pmic_regs[kVcn33a.voltage] = pmic_regs[kVcn33b.voltage] = 0x0F05; /* 3.5 V, and bits that are not ours */
        top[0x02C] = kRadioChipId;
        top[0x134] = 0x00AB00B5; /* conditions 1 and 3 */
    }

    /* As Linux leaves it: powered, its firmware running, its DMA too. */
    void left_by_linux() {
        for (const Rail &r : {kVcn18, kVcn13}) pmic_regs[r.control] = 3;
        pmic_regs[kVcn33a.enable_set] = 0x8060;
        pmic_regs[kVcn33b.enable_set] = 0x8040;
        regs[0x10006000] = 0; /* writes to the power switches need the key again */
        key = true;
        regs[0x10005450] |= 0x11110000;
        regs[0x10005460] = 0x31111111;
        regs[0x10006304] = 0x0D;
        regs[0x10007018] = 0;
        regs[kBusSleepRx] = regs[kBusSleepTx] = 0;
        regs[kHostClock] = 1;
        power_changed();
        key = false;
        released_at = 0;
        pin_out = pin_high = true;
        regs[0x10005050] = regs[0x10005150] = 1u << 20;
        regs[0x18001860] = 1;
        regs[kWifiReady] = 3;
        for (uint32_t dma : kDmaEngines) regs[dma + kDmaControl] = 0x5820D075 | kTxBusy;
    }

    bool pmic_read(uint16_t reg, uint16_t &value) {
        value = pmic_regs[reg];
        for (const Rail &r : {kVcn18, kVcn13})
            if (reg == r.state) value = rail(r) || (r.control == kVcn18.control && rail_stays);
        for (const Rail &r : {kVcn33a, kVcn33b}) /* the hardware switches them */
            if (reg == r.state) value = permitted(r) && on;
        return pmic;
    }
    bool takes_write() {
        if (dead_after == 0) return false;
        if (dead_after > 0) --dead_after;
        if (lost_writes > 0) return --lost_writes, false;
        return pmic;
    }
    bool pmic_update(uint16_t expected, uint16_t reg, uint16_t mask, uint16_t value) {
        if (mask == 0xFFFF || !malum::mt6893_pmic::radio_write(reg, mask, value)) return wrong("power chip write not allowed", reg), false;
        if (!takes_write() || pmic_regs[reg] != expected) return false;
        for (const Rail &r : {kVcn13, kVcn33a, kVcn33b})
            if (reg == r.voltage) {
                if (r.control == kVcn13.control ? rail(r) : permitted(r)) wrong("voltage changed while the rail is on", reg);
                if (!voltage_sticks) return true;
            }
        for (int i : {0, 1}) {
            const Rail &r = i ? kVcn13 : kVcn18;
            if (reg != r.control || !(mask & value & 1)) continue;
            if (!i && rail_off_at) rested = now_us() - rail_off_at;
            if (!i && rail_off_at && rested < 50000) wrong("on again without a pause", reg);
            if (i && (!rail(kVcn18) || now_us() - rail_on_at[0] < 240)) wrong("VCN13 before VCN18 is steady", reg);
            if (i && pmic_regs[r.voltage] != 0x0400) wrong("VCN13 with another voltage", reg);
            rail_on_at[i] = now_us();
        }
        if ((reg == kVcn18.control || reg == kVcn13.control) && pmic_regs[reg] & mask & ~value & 1) rail_off_at = now_us();
        pmic_regs[reg] = static_cast<uint16_t>((pmic_regs[reg] & ~mask) | (value & mask));
        pin_180();
        return true;
    }
    bool pmic_write(uint16_t reg, uint16_t value) {
        if (!malum::mt6893_pmic::radio_write(reg, 0xFFFF, value)) return wrong("power chip write not allowed", reg), false;
        if (!takes_write()) return false;
        for (const Rail &r : {kVcn18, kVcn13, kVcn33a, kVcn33b}) {
            if (reg == r.enable_set && (r.control == kVcn33a.control || r.control == kVcn33b.control) &&
                (pmic_regs[r.voltage] & r.voltage_mask) != r.voltage_code)
                wrong("rail permitted before its voltage is right", reg);
            if (reg == r.enable_set) pmic_regs[r.enable_set] |= value;
            if (reg == r.enable_set + 2) pmic_regs[r.enable_set] &= static_cast<uint16_t>(~value);
        }
        return true;
    }
    bool rail(const Rail &r) { return pmic_regs[r.control] & 1; }
    bool permitted(const Rail &r) { return (pmic_regs[r.enable_set] & 0x7FFF) != 0; }

    /* Pin 180 tells the radio chip its crystal when its reset ends, and must not feed a chip without supply. */
    bool pin_out = false, pin_high = false;
    bool pin_free() { return !(regs[0x10005460] >> 16 & 7); }
    void pin_180() {
        if (pin_free() && pin_out && pin_high && !(rail(kVcn18) && rail(kVcn13))) wrong("pin 180 feeds a chip without supply", 0x10005460);
    }
    /* What the front end needs while it adjusts itself, and what must still be as it was after power-on. */
    void adjustment(uint32_t value) {
        const std::pair<uint32_t, uint32_t> set[] = {{0x18003010, 0}, {0x18003018, 0x144B0160}, {0x18003040, 0x10990C13}, {0x18003058, 0xCD258051},
                                                     {0x18003078, 0xC5258251}, {0x18003094, 0xC5258251}, {0x18003100, 0x10990C13}};
        for (const auto &[at, want] : set)
            if (regs[at] != want) wrong("adjustment without its setting", at);
        for (uint32_t at : {0x380u, 0x390u})
            if (top[at] != 0x000E8002) wrong("adjustment with a regulator on", at);
        if (top[0x070] != 0x80000000) wrong("adjustment with the lines connected", 0x070);
        for (uint32_t at : {0x18003004u, 0x180030F4u, 0x18001834u, 0x1800183Cu, 0x18001844u, 0x1800184Cu, 0x18001854u, 0x18001C00u, 0x18001A00u})
            if (const auto it = power_on().find(at); regs[at] != (it == power_on().end() ? 0 : it->second)) wrong("changed before the adjustment", at);
        if (permitted(kVcn33a) || permitted(kVcn33b)) wrong("3.3 V permitted before the adjustment", 0);
        if (value >> 17 & 0x1F && (regs[0x18003008] >> 20 & 3) != 3) wrong("adjustment without its PLLs", 0x18003000);
        if (value >> 17 & 0x1F) ++adjustments;
    }
    unsigned adjustments = 0;

    /* Everything is as before the first start. */
    bool all_off() {
        return !on && !rail(kVcn18) && !rail(kVcn13) && !permitted(kVcn33a) && !permitted(kVcn33b) &&
               regs[0x10005450] == 0x2222 && regs[0x10005460] == 0x30000000 && !pin_out && !pin_high && !(regs[kHostClock] & 1) &&
               (regs[0x10006304] & 0x1F) == 0x12 && (regs[0x10007018] & 0x200);
    }

    /* Made up: what must become 0 is not 0 after power-on. */
    static const std::map<uint32_t, uint32_t> &power_on() {
        static const std::map<uint32_t, uint32_t> values = {
            {0x18060124, 1}, {0x18000038, 0xFF}, {0x18000050, 1}, {0x18001834, 1}, {0x18001838, 0x8000}, {0x18001840, 0x8000}, {0x18001848, 0x8000},
            {0x18001850, 0x8000}, {0x18001A00, 0x800000}, {0x18001B00, 7}, {0x1800400C, 0x80FF}, {0x18003010, 1},
            {0x18005030, 1}, {0x18005034, 1}, {0x18005040, 1}, {0x18005064, 1}, {0x18052838, 9}, {0x18050010, 9}, {0x18053FFC, 9}};
        return values;
    }

    bool key = false;
    void power_changed() {
        const uint32_t c = regs[0x10006304];
        const bool rails = rail(kVcn18) && rail(kVcn13), good = power_good;
        if ((c & 4) && !rails) wrong("power switch without rails", 0x10006304);
        if ((c & 4) && !regs[kPowerStatus] && now_us() - rail_on_at[1] < 240) wrong("power switch before VCN13 is steady", 0x10006304);
        regs[kPowerStatus] = ((c & 4) && good) || (!powers_down && regs[kPowerStatus]) ? 2 : 0;
        regs[0x10006170] = (c & 8) && good ? 2 : 0;
        const bool runs = (regs[kPowerStatus] & 2) && (regs[0x10006170] & 2) && !(c & 0x12) && (c & 1) &&
                          !(regs[0x10007018] & 0x200);
        if (runs && !released_at) released_at = now;
        if (!runs) released_at = 0;
        const bool open = runs && !(regs[kBusSleepRx] & 4) && !(regs[kBusSleepTx] & 1u << 13) && (regs[kHostClock] & 1);
        if (open == on) return;
        on = open;
        for (auto it = regs.lower_bound(0x18000000); it != regs.end();) it = regs.erase(it);
        for (auto *r : {&tx_chip, &rx_chip})
            for (auto &[at, index] : *r) index = 0;
        processor.clear();
        events.clear();
        data.clear();
        left_over.clear();
        own_at = idle_at = ready_at = calibrated_at = 0;
        regs[kWifiOwn] = 4;
        for (const auto &[at, value] : power_on()) regs[at] = value;
        std::memset(semaphore, 0, sizeof(semaphore));
    }

    bool asleep() override {
        const bool may = regs[0x18001860] & 1;
        return may && !(regs[kWakeWifi] & 1) && !(regs[0x180601A8] & 1) && owned() == false;
    }

    void on_time() override {
        if (idle_at && now >= idle_at) idle_at = 0, regs[0x184C1604] = 0x1D1E;
        if (ready_at && now >= ready_at) ready_at = 0, regs[kWifiReady] = 3;
        if (calibrated_at && now >= calibrated_at) {
            calibrated_at = 0;
            Buffer p(28); /* the header and the record form of the command */
            put32(p, 0, calibration_magic);
            p[4] = 1, p[5] = 1, p[6] = 20, p[8] = 1, p[10] = 16;
            p[12] = 0x81, p[13] = calibration_status;
            put32(p, 16, 0x8FD00000), put32(p, 20, 0x1234), put32(p, 24, 40);
            events.push_back(loader_event(5, calibration_sequence, p));
        }
    }

    uint32_t rd(uint32_t at) {
        if (at == kInfraId && allowed(at)) return now_us() - released_at > 5000 && id_good ? kInfraIdValue : 0;
        if (at == kSleepStatus && allowed(at)) return (now_us() & 0) | (asleep() ? 0x20 : 0) | regs[at];
        if (at >= 0x18072000 && at < 0x18072080) {
            if (!allowed(at)) return kDeadRead;
            now += 1;
            const unsigned n = (at - 0x18072000) / 4;
            if (stuck_until && now >= stuck_until) stuck_semaphore = -1, stuck_until = 0;
            if (static_cast<int>(n) == stuck_semaphore || semaphore[n]) return 0;
            semaphore[n] = true;
            return 1;
        }
        if (at == 0x18005008 && allowed(at)) return regs[0x18001900] & 2 ? 0 : 1u << 26;
        if (at == 0x184B0010 && allowed(at)) return wifi_bus() ? 0x20010000 : 0;
        if (at >= 0x18500000 && at < 0x18510000 && allowed(at)) return window_works ? processor[regs[0x18001120] + at - 0x18500000] : 0;
        if (at == 0x18060000) allowed(at);
        if (at < 0x18000000) return now += 1, regs[at];
        return Chip::rd(at);
    }
    bool wifi_power() { return (regs[0x18000000] & 0x80) && regs[0x180602CC] & 4; }
    bool wifi_bus() { return wifi_power() && !(regs[0x18001620] & 9) && !(regs[0x18001624] & 9); }

    void wr(uint32_t at, uint32_t value) {
        static const uint32_t shared[] = {0x10006000, 0x10006304, 0x1020E504, 0x10005054, 0x10005058, 0x10005154, 0x10005158, 0x10005450, 0x10005460,
                                          0x11EA0000, 0x11EA0054, 0x11EA0058, 0x11EA0074, 0x11EA0078};
        now += 1;
        if (at < 0x18000000) {
            if (at == 0x10007018) {
                if (value >> 24 != 0x88) wrong("reset register without its key", at);
                regs[at] = value & 0xFFFFFF;
            } else if (at == 0x10001718) {
                if (bus_opens && regs[kPowerStatus]) regs[kBusSleepRx] &= ~(value << 1);
            } else if (at == 0x10001714) {
                if (bus_closes) regs[kBusSleepRx] |= value << 1;
            } else if (at == 0x100012A4) {
                if (bus_opens && regs[kPowerStatus]) regs[kBusSleepTx] &= ~value;
            } else if (at == 0x100012A0) {
                if (bus_closes) regs[kBusSleepTx] |= value;
            } else {
                bool known = false;
                for (uint32_t s : shared) known |= s == at;
                if (!known) return wrong("write to a shared block", at);
                if (at == 0x10006000) key = (value & 0xFFFF0001) == 0x0B160001;
                if (at == 0x10006304 && !key) return wrong("power switch without the key", at);
                if (at >= 0x10005054 && at <= 0x10005158) {
                    if (value != 1u << 20) wrong("a pin that is not ours", at);
                    (at < 0x10005100 ? pin_out : pin_high) = (at & 0xF) == 4;
                    regs[0x10005050] = pin_out ? 1u << 20 : 0, regs[0x10005150] = pin_high ? 1u << 20 : 0;
                    return pin_180();
                }
                regs[at] = value;
                if (at == 0x10005460) pin_180();
            }
            return power_changed();
        }
        if (!allowed(at)) return;
        if (at >= 0x18072200 && at < 0x18072280) return void(semaphore[(at - 0x18072200) / 4] = false);
        if (at == 0x18001900 && value & 1 && !(regs[at] & 1) && !(pin_free() && pin_out && pin_high))
            wrong("the radio chip cannot see which crystal it has", at);
        if (at == 0x18003000 && value) adjustment(value);
        if (at == 0x18003008 && !semaphore[20]) wrong("the PLLs without their semaphore", at);
        if ((at == 0x18052830 || at == 0x18052834) && !semaphore[19]) wrong("a shared word without its semaphore", at);
        if (at == 0x18004054) {
            if (!semaphore[11]) wrong("serial link without its semaphore", at);
            const uint32_t target = regs[0x18004050];
            if (target >> 12 == 0xB) regs[0x18004058] = radio_good ? top[target & 0xFFF] : 0;
            else if (target >> 12 == 0xA) {
                if (top[0x02C] != kRadioChipId) wrong("write to an unknown radio chip", target);
                top[target & 0xFFF] = value;
                if ((target & 0xFFF) == 0x108 && value & 1u << 30) top[0x108] = (value & ~(1u << 30)) | 1u << 29;
            } else wrong("serial link command", target);
            return;
        }
        if (at == kWakeWifi || at == 0x180601A8) return void(regs[at] = value);
        if (at == 0x18000000) {
            if (value >> 16 != 0x5746) wrong("Wi-Fi power without its key", at);
            regs[at] = value & 0xFFFF;
            regs[0x180602CC] = value & 0x80 ? 4 : 0;
            if (!(value & 0x80)) regs[0x184C1604] = regs[kWifiReady] = 0, processor.clear(), idle_at = ready_at = 0, regs[kWifiOwn] = 4;
            return;
        }
        if (at == 0x18001620 || at == 0x18001624) return void(regs[at] = value & 1 ? (bus_closes ? 9 : 1) : 0);
        if (at == 0x18000010) {
            const bool run = value & 1 && !(regs[at] & 1);
            regs[at] = value;
            if (!run) return;
            ++starts;
            if (starts == fail_off) powers_down = false;
            if (!wifi_bus()) wrong("processor started without its bus", at);
            if ((regs[0x18003008] >> 20 & 3) != 3) wrong("processor started without bus clocks", at);
            if (regs[0x18001120] != 0x89040000) wrong("processor started without its start address", at);
            barrier_check();
            for (const MemoryImage &r : roms)
                if (std::memcmp(&firmware_memory[r.offset], r.body.data, r.body.count)) wrong("ROM addition missing", r.offset);
            if (idle_loop && starts != fail_start) idle_at = now + 5000;
            firmware_is_busy(5000);
            return;
        }
        if (at >= 0x18500000 && at < 0x18510000) {
            if (!owned() && at != 0x185001DC && at != 0x185001E0) wrong("window without ownership", at);
            processor[regs[0x18001120] + at - 0x18500000] = value;
            return;
        }
        Chip::wr(at, value);
    }
    void barrier_check() {
        if (!stores.empty()) wrong("start before a barrier", 0);
    }

    void to_memory(uint32_t at, const void *from, uint32_t bytes) {
        if (at - kFirmwareMemory >= kFirmwareMemoryBytes) return Chip::to_memory(at, from, bytes);
        if (at % 4 || bytes > kFirmwareMemoryBytes - (at - kFirmwareMemory)) return wrong("firmware memory", at);
        std::memcpy(&firmware_memory[at - kFirmwareMemory], from, bytes);
    }

    void firmware_is_busy(uint32_t from_us) {
        if (busy_semaphore >= 0) stuck_semaphore = busy_semaphore, stuck_until = now + from_us + busy_us;
    }

    static Buffer loader_event(uint8_t id, uint8_t sequence, const Buffer &payload) {
        Buffer b(32);
        b[28] = id;
        b[29] = sequence;
        b.insert(b.end(), payload.begin(), payload.end());
        put32(b, 0, static_cast<uint32_t>(b.size()) | 7u << 27);
        put32(b, 24, static_cast<uint32_t>(b.size() - 24) | 0xE000u << 16);
        return b;
    }
    void command(const Buffer &c) override {
        if (regs[kWifiReady] == 3) return Chip::command(c);
        if (regs[0x184C1604] != 0x1D1E) return wrong("command to a processor that does not run", c[36]);
        if (!answers) return;
        switch (c[36]) {
        case 0x40:
            if (!loaded({kPatchAddress, patch, false})) wrong("patch differs", 0);
            events.push_back(loader_event(1, c[39], {patch_status, 0, 0, 0}));
            break;
        case 0x08: {
            uint32_t magic;
            std::memcpy(&magic, &c[64], 4);
            if (magic != 0x556789AA || c[68] != 4 || c[69] != 1 || c[70] + c[71] * 256u != c.size() - 72)
                wrong("calibration command", 8);
            calibration_sequence = c[39];
            calibrated_at = now + 1000000;
            ++calibrations;
            break;
        }
        case 0x41:
            for (const Region &r : expected)
                if (!loaded(r)) wrong("firmware part differs", r.address);
            events.push_back(loader_event(1, c[39], {firmware_status, 0, 0, 0}));
            if (firmware_starts) ready_at = now + 30000;
            break;
        default: wrong("unknown loader command", c[36]);
        }
    }
    Bytes patch{};
    bool loaded(const Region &r) {
        if (r.to_memory) return !std::memcmp(&firmware_memory[r.address], r.body.data, r.body.count);
        for (uint32_t i = 0; i < r.body.count; ++i)
            if ((processor[r.address + (i & ~3u)] >> (i & 3) * 8 & 0xFF) != r.body.data[i]) return false;
        return true;
    }
};
} // namespace model

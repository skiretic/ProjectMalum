// SPDX-License-Identifier: MIT
#pragma once
/* Power of the MT6893's radio subsystem, shared by Wi-Fi and Bluetooth: rails, pins, conn_infra, the MT6635 radio chip.
 *
 * The first radio switches all of it on, the last one off. The caller holds one lock around every function here, since
 * Wi-Fi and Bluetooth run in threads of their own. From infra_on() on the hardware may put conn_infra to sleep whenever
 * nobody asks for it: hold a wake request (Awake) around every access outside the host CSR.
 *
 * Beyond mt6893_connsys.hpp, Bus has
 *   bool pmic_read(uint16_t reg, uint16_t &value);              the MT6359 power chip
 *   bool pmic_update(uint16_t expected, uint16_t reg, uint16_t mask, uint16_t value);   only if it still reads as expected
 *   bool pmic_write(uint16_t reg, uint16_t value);              for registers that set or clear the written bits
 * and must refuse whatever radio_write() of mt6893_pmic.hpp refuses.
 *
 * Registers, values and the order from the vendor's Linux (GPL-2.0), not in mainline:
 * drivers/misc/mediatek/connectivity/conninfra/platform/mt6893/mt6893_pos.c, through a written description.
 * calibrate_front_end() and kFrontEnd follow that file closely. To be rewritten from the facts alone. */

#include "mt6893_connsys.hpp"

namespace malum::mt6893_connsys {

enum class Radio : uint8_t {
    Bluetooth = 0,
    Wifi = 3
}; /* bit in "radios on" and in the radio chip's clock votes */
inline constexpr unsigned kWifiFirmwareVote = 6u, kBluetoothFirmwareVote = 5u, kInfraVote = 4u;

inline constexpr uint32_t kRadioChipId = 0x66358A11u;
inline constexpr uint32_t kSysram = 0x18050000u, kSysramBytes = 0x4000u;
inline constexpr uint32_t kRadiosOn = kSysram + 0x2834u, kClockVotes = kSysram + 0x2830u;

/* --- rails --- */

struct Rail {
    uint16_t control, state, enable_set, mode_set;
    uint16_t voltage, voltage_mask, voltage_code; /* 0: fixed */
};
/* Clear registers are 2 after the set registers. VCN13 has a fine field too, which Linux raises for Bluetooth. The low
 * bits of the others are not described and stay as they are. */
inline constexpr Rail kVcn18 = {0x1C2Eu, 0x1C32u, 0x1C36u, 0x1C3Cu, 0u, 0u, 0u};                /* 1.8 V */
inline constexpr Rail kVcn13 = {0x1C1Cu, 0x1C20u, 0x1C24u, 0x1C2Au, 0x202Eu, 0x0F0Fu, 0x0400u}; /* 1.3 V */
inline constexpr Rail kVcn33a = {0x1BE2u, 0x1BE6u, 0x1BEAu, 0x1BF0u,
                                 0x1F98u, 0x0F00u, 0x0D00u}; /* 3.3 V, both radios */
inline constexpr Rail kVcn33b = {0x1C08u, 0x1C0Cu, 0x1C10u, 0x1C16u,
                                 0x1F9Cu, 0x0F00u, 0x0D00u}; /* 3.3 V, Wi-Fi */
/* The converter in front of VCN13 also feeds the memory cells of the processors and of the GPU: only ever read it.
 * 1.35 to 1.4625 V has been seen with a working radio. */
inline constexpr uint16_t kVs2Voltage = 0x18B4u, kVs2Mask = 0x7Fu, kVs2Lowest = 0x2Cu, kVs2Highest = 0x35u;
inline constexpr uint16_t kCommonBits = 0xF0u, kRailABits = 0x60u, kRailBBits = 0x40u;
inline constexpr uint16_t kRailEnable = 1u, kRailLowPower = 2u;
inline constexpr uint32_t kRailSettleUs = 240u;

/* --- tables --- */

struct Step {
    uint32_t at, mask, value;
};

/* Commands that the hardware sends to the radio chip when it falls asleep and wakes up. */
inline constexpr Step kSleepCommands[] = {
    {0x04, 0x1F, 8},         {0x10, 0xFFFF, 0xA03C},  {0x14, 0xFFFF, 0xA03C},  {0x18, 0xFFFF, 0xAA18},
    {0x1C, 0xFFFF, 0xAA18},  {0x20, 0xFFFF, 0xA0C8},  {0x24, 0xFFFF, 0xAA00},  {0x28, 0xFFFF, 0xA0B4},
    {0x2C, 0xFFFF, 0xA34C},  {0x30, ~0u, 0},          {0x34, ~0u, 0},          {0x40, ~0u, 0},
    {0x44, ~0u, 0xFFFFFFFF}, {0x48, ~0u, 0x19},       {0x4C, ~0u, 0x10400},    {0x50, ~0u, 0x57400000},
    {0x54, ~0u, 0x57400000}, {0x60, ~0u, 1},          {0x64, ~0u, 0},          {0x68, ~0u, 0x00040019},
    {0x6C, ~0u, 0x00410440}, {0x70, ~0u, 0x0AF40A04}, {0x74, ~0u, 0x00A00090}, {0x78, ~0u, 0x009C008C},
    {0x7C, 0xFFF, 0xA08},    {0x80, 0xFFF, 0x094},    {0x84, 0xFFF, 0x02C},    {0x88, ~0u, 0x0AFC0A0C},
    {0x8C, 0xFFF, 0x0F0},    {0x90, 0xFFF, 0x0F4},    {0x94, 0xFFF, 0x0FC},    {0x98, 0xFFF, 0x0F8},
};
inline constexpr Step kSleepWithWifi[] = {
    {0x38, ~0u, 0x74E0FFF5}, {0x3C, ~0u, 0x76E8FFF5}, {0x58, ~0u, 0x44E0FFF5}, {0x5C, ~0u, 0x44E0FFF5}};
inline constexpr Step kSleepBluetoothOnly[] = {
    {0x38, ~0u, 0x74E03F75}, {0x3C, ~0u, 0x76E83F75}, {0x58, ~0u, 0x44E03F75}, {0x5C, ~0u, 0x44E03F75}};
inline constexpr uint32_t kSleepCommandBase = 0x18005000u;

inline constexpr Step kDigital[] = {{0x18052838, ~0u, 3},
                                    {0x18000038, ~0u, 0},
                                    {0x1800003C, ~0u, 0xFF},
                                    {0x18000050, ~0u, 0},
                                    {0x18000054, ~0u, 1}};

/* The analog front end, before its calibration. */
inline constexpr Step kFrontEnd[] = {{0x18003010, ~0u, 0},          {0x18003018, ~0u, 0x144B0160},
                                     {0x18003040, ~0u, 0x10990C13}, {0x18003100, ~0u, 0x10990C13},
                                     {0x18003058, ~0u, 0xCD258051}, {0x18003078, ~0u, 0xC5258251},
                                     {0x18003094, ~0u, 0xC5258251}};
inline constexpr Step kPll[] = {{0x180030F4, 0x7FFF7FFF, 0x03140521}, {0x18003004, 0xCF, 0x4F}};

inline constexpr Step kLowPowerBefore[] = {{0x18060184, 0xE00, 0xE00},
                                           {0x18001860, 0xF000, 0x1000},
                                           {0x1800183C, ~0u, 0x02080706},
                                           {0x18001844, ~0u, 0x02080706},
                                           {0x1800184C, ~0u, 0x02080706},
                                           {0x18001854, ~0u, 0x02080706},
                                           {0x18001838, 0x8000, 0},
                                           {0x18001840, 0x8000, 0},
                                           {0x18001848, 0x8000, 0},
                                           {0x18001850, 0x8000, 0},
                                           {0x18001834, 0x70, 0x70},
                                           {0x18001C00, 1, 1},
                                           {0x18001834, 1, 0},
                                           {0x18001C00, 0x40000, 0x40000},
                                           {0x18001C00, 0x7FF0, 0x3FF0}};
inline constexpr Step kLowPowerMiddle[] = {{0x18001A00, 0x10000000, 0x10000000}, {0x180010F0, 0x1B, 0x1B}};
inline constexpr Step kLowPowerLast[] = {{0x18000090, ~0u, 6},
                                         {0x18001860, 0x200, 0x200},
                                         {0x18001A00, 0x800000, 0},
                                         {0x18001860, 1, 1}}; /* from here on it may sleep */
inline constexpr uint32_t kHangDetector = 0x1800F000u, kHangDetectorValue = 0x32C8001Cu;

template <class Bus, unsigned N> void apply(Bus &bus, const Step (&steps)[N], uint32_t base = 0u) noexcept {
    for (const Step &s : steps) {
        if (s.mask == ~0u)
            bus.wr(base + s.at, s.value);
        else
            change(bus, base + s.at, s.mask, s.value);
    }
}

/* --- the machine --- */

inline constexpr uint32_t kOffMs = 50u; /* between off and on; Linux leaves about 20 */
inline constexpr uint32_t kOffAfterFailureMs = 500u;

template <class Bus> class Power {
  public:
    explicit Power(Bus &bus) noexcept : bus_(bus) {}

    bool on() const noexcept { return on_; }
    bool has(Radio r) const noexcept { return (radios_ & mask(r)) != 0u; }

    /* Rails, conn_infra and the radio chip for one more radio. On failure everything that this call switched on is off
     * again; a radio that was on before keeps running. */
    bool switch_on(Radio radio) noexcept {
        if (has(radio)) return true;
        if (on_) return add_radio(radio);
        if ((bus_.rd(kRailMode) & 1u) == 0u) {
            MT6893_RADIO_LOG(bus_, "the power chip does not follow the clock request: not supported\n");
            return false;
        }
        if (left_on_ && !force_off()) {
            MT6893_RADIO_LOG(bus_, "not switched on: it did not go off the last time\n");
            return false;
        }
        rest();
        const uint64_t start = bus_.now_us();
        if (!rails_as_expected()) return false; /* nothing was written */
        if (!common_rails(true)) {
            MT6893_RADIO_LOG(bus_, "power-on failed: common rails\n");
            if (!common_rails(false)) left_on_ = true;
            return false;
        }
        pins(true);
        const char *const failed = power_infra();
        if (!failed) {
            on_ = true; /* registers may be used */
            const char *const next = configure(radio);
            if (!next && radio_rails(radio, true)) {
                radios_ = mask(radio);
                MT6893_RADIO_LOG(bus_, "conn_infra on in %u ms\n",
                                 static_cast<unsigned>((bus_.now_us() - start) / 1000u));
                return true;
            }
            MT6893_RADIO_LOG(bus_, "power-on failed: %s\n", next ? next : "radio rails");
        } else {
            MT6893_RADIO_LOG(bus_, "power-on failed: %s\n", failed);
        }
        (void)force_off();
        return false;
    }

    /* The radio's own part is off. False: some of it stays on, and the log says what. */
    bool switch_off(Radio radio) noexcept {
        if (!has(radio)) return true;
        if (radios_ == mask(radio)) {
            (void)wake(radio);
            return force_off();
        }
        const bool ok = radio_rails(radio, false);
        radios_ &= ~mask(radio);
        if (wake(other(radio))) {
            change(bus_, kRadiosOn, mask(radio), 0u);
            (void)configure_radios();
            release(other(radio));
        }
        return ok;
    }

    /* For a subsystem that no longer answers, and for one that Linux left on: touches nothing inside it. Both radios
     * lose everything. */
    bool force_off() noexcept {
        radios_ = 0u; /* so that no rail counts as shared */
        open_power_registers();
        bool ok = radio_rails(Radio::Wifi, false);
        bus_.wr(0x100012A0u, 0x2000u);
        const bool tx = poll(bus_, 100u, 1000u, [&] { return (bus_.rd(kBusSleepTx) & bit(13)) != 0u; });
        bus_.wr(0x100012A0u, 0x4000u);
        const bool tx2 = poll(bus_, 100u, 1000u, [&] { return (bus_.rd(kBusSleepTx) & bit(14)) != 0u; });
        bus_.wr(0x10001714u, 0x2u);
        const bool rx = poll(bus_, 10u, 1000u, [&] { return (bus_.rd(kBusSleepRx) & bit(2)) != 0u; });
        /* 1 1 0 is normal: Linux never sees the third one either, and the next power-on works. */
        if (!tx || !tx2 || !rx) MT6893_RADIO_LOG(bus_, "bus did not close: %u %u %u\n", tx, tx2, rx);
        change(bus_, kPowerControl, bit(1), bit(1));
        change(bus_, kPowerControl, bit(0), 0u);
        reset_line(true);
        change(bus_, kPowerControl, bit(4), bit(4));
        bus_.us(1u);
        change(bus_, kPowerControl, bit(2), 0u);
        change(bus_, kPowerControl, bit(3), 0u);
        const bool dark = poll(bus_, 10u, 500u, [&] {
            return ((bus_.rd(kPowerStatus) | bus_.rd(kPowerStatus2)) & bit(1)) == 0u;
        });
        if (!dark)
            MT6893_RADIO_LOG(bus_, "conn_infra STAYS ON: %#x %#x\n", bus_.rd(kPowerStatus),
                             bus_.rd(kPowerStatus2));
        change(bus_, kHostClock, bit(0), 0u);
        pins(false);
        ok = common_rails(false) && ok && dark;
        log_rails();
        on_ = false;
        left_on_ = !ok;
        off_at_us_ = bus_.now_us();
        was_off_ = true;
        clear_counts();
        return ok;
    }

    /* The next switch_on() from no power waits longer, so that nothing of a start that failed is left in the chip. */
    void rest_longer() noexcept { rest_ms_ = kOffAfterFailureMs; }

    /* Each radio has a wake request of its own; nested requests are counted. */
    bool wake(Radio radio) noexcept {
        if (!on_) return false;
        if (!read_bus_state(bus_).on()) { /* an access through a closed gate can stop the whole bus */
            MT6893_RADIO_LOG(bus_, "conn_infra is off or closed\n");
            return false;
        }
        const uint32_t at = wake_register(radio);
        if (wakes_[index(radio)]++ == 0u) bus_.wr(at, bus_.rd(at) | 1u);
        if (poll(bus_, 10u, 1000u, [&] { return (bus_.rd(kSleepStatus) & bit(5)) == 0u; }) &&
            bus_.rd(kInfraId) == kInfraIdValue)
            return true;
        MT6893_RADIO_LOG(bus_, "conn_infra does not wake up\n");
        release(radio);
        return false;
    }
    void release(Radio radio) noexcept {
        uint32_t &n = wakes_[index(radio)];
        if (!on_ || n == 0u || --n != 0u) return;
        const uint32_t at = wake_register(radio);
        bus_.wr(at, bus_.rd(at) & ~1u);
    }

    /* The clocks that a radio's processor needs while it starts or stops. Awake. */
    bool bus_clocks(bool want) noexcept {
        if (want ? bus_clocks_++ != 0u : (bus_clocks_ == 0u || --bus_clocks_ != 0u)) return true;
        if (!take(kSemBusClock)) {
            if (want) --bus_clocks_;
            return false;
        }
        const unsigned order[2] = {want ? 21u : 20u, want ? 20u : 21u};
        for (const unsigned b : order) {
            change(bus_, 0x18003008u, bit(b), want ? bit(b) : 0u);
            if (want) bus_.us(b == 21u ? 30u : 50u);
        }
        give(kSemBusClock);
        return true;
    }

    /* A vote for the radio chip's clock: a user's own, or the one that a dead firmware can no longer take back. */
    bool clock_vote(unsigned who, bool want) noexcept {
        if (!take(kSemClockVotes)) return false;
        const uint32_t before = bus_.rd(kClockVotes), after = want ? before | bit(who) : before & ~bit(who);
        bus_.wr(kClockVotes, after);
        bool ok = true;
        if (before == 0u && after != 0u) {
            change(bus_, 0x18001900u, bit(1), bit(1));
            ok = poll(bus_, 100u, 50u, [&] { return (bus_.rd(0x18005008u) & bit(26)) == 0u; });
        } else if (before != 0u && after == 0u) {
            change(bus_, 0x18001900u, bit(1), 0u);
        }
        give(kSemClockVotes);
        return ok;
    }

    bool chip_read(uint32_t at, uint32_t &value) noexcept {
        if (!take(kSemSpi)) return false;
        const bool ok = spi_read(at, value);
        give(kSemSpi);
        return ok;
    }

  private:
    void rest() noexcept {
        const uint64_t off = was_off_ ? (bus_.now_us() - off_at_us_) / 1000u : rest_ms_;
        if (off < rest_ms_) bus_.ms(static_cast<uint32_t>(rest_ms_ - off));
        rest_ms_ = kOffMs;
    }

    static constexpr uint32_t kPowerControl = 0x10006304u, kPowerStatus2 = 0x10006170u;
    static constexpr unsigned kSemSpi = 11u, kSemClockVotes = 19u, kSemBusClock = 20u;
    static constexpr uint32_t mask(Radio r) noexcept { return bit(static_cast<unsigned>(r)); }
    static constexpr unsigned index(Radio r) noexcept { return r == Radio::Wifi ? 1u : 0u; }
    static constexpr Radio other(Radio r) noexcept {
        return r == Radio::Wifi ? Radio::Bluetooth : Radio::Wifi;
    }
    static constexpr uint32_t wake_register(Radio r) noexcept {
        return r == Radio::Wifi ? kWakeWifi : 0x180601A8u;
    }
    void clear_counts() noexcept { wakes_[0] = wakes_[1] = bus_clocks_ = 0u; }

    /* The power chip may be busy with others. A write that is lost must not go unnoticed. */
    bool rail_write(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
        for (unsigned i = 0u; i < 3u; ++i) {
            uint16_t now = 0u;
            if (mask == 0xFFFFu ? bus_.pmic_write(reg, value)
                                : bus_.pmic_read(reg, now) && bus_.pmic_update(now, reg, mask, value))
                return true;
            bus_.ms(2u);
        }
        MT6893_RADIO_LOG(bus_, "rails: the power chip does not take %#x for %#x\n", value, reg);
        return false;
    }

    /* Before the first write. */
    bool rails_as_expected() noexcept {
        uint16_t vs2 = 0u, a = 0u, b = 0u;
        if (!bus_.pmic_read(kVs2Voltage, vs2) || !bus_.pmic_read(kVcn33a.control, a) ||
            !bus_.pmic_read(kVcn33b.control, b)) {
            MT6893_RADIO_LOG(bus_, "rails: the power chip does not answer\n");
            return false;
        }
        const uint16_t code = vs2 & kVs2Mask;
        if (code < kVs2Lowest || code > kVs2Highest) {
            MT6893_RADIO_LOG(bus_, "rails: VS2 has the unexpected code %#x, not touched\n", code);
            return false;
        }
        if (((a | b) & kRailEnable) != 0u) {
            MT6893_RADIO_LOG(bus_, "rails: somebody holds VCN33 on (%#x %#x), not touched\n", a, b);
            return false;
        }
        return true;
    }

    void log_rails() noexcept {
        uint16_t v[4] = {0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu};
        const uint16_t at[4] = {kVcn13.state, kVcn18.state, kVcn33a.state, kVcn33b.state};
        for (unsigned i = 0u; i < 4u; ++i)
            (void)bus_.pmic_read(at[i], v[i]);
        MT6893_RADIO_LOG(bus_, "rail states: VCN13 %u VCN18 %u VCN33 %u %u\n", v[0] & 1u, v[1] & 1u,
                         v[2] & 1u, v[3] & 1u);
    }

    /* The rail is off. It is not enabled unless the voltage reads back right. */
    bool voltage(const Rail &r) noexcept {
        if (r.voltage == 0u) return true;
        uint16_t now = 0u;
        if (!bus_.pmic_read(r.voltage, now)) return false;
        if ((now & r.voltage_mask) == r.voltage_code) return true;
        MT6893_RADIO_LOG(bus_, "rail %#x: voltage code %#x -> %#x\n", r.control, now & r.voltage_mask,
                         r.voltage_code);
        /* Only on top of the value that was looked at: the other bits of this register are a regulator's too. */
        if (!bus_.pmic_update(now, r.voltage, r.voltage_mask, r.voltage_code)) {
            MT6893_RADIO_LOG(bus_, "rails: the power chip does not take the voltage of %#x\n", r.control);
            return false;
        }
        if (!bus_.pmic_read(r.voltage, now)) return false;
        if ((now & r.voltage_mask) == r.voltage_code) return true;
        MT6893_RADIO_LOG(bus_, "rail %#x keeps the voltage code %#x\n", r.control, now);
        return false;
    }

    bool common_rails(bool want) noexcept {
        if (!want) {
            const bool a = rail_write(kVcn13.control, kRailEnable, 0u);
            return rail_write(kVcn18.control, kRailEnable, 0u) && a;
        }
        const auto one = [&](const Rail &r) {
            if (!rail_write(r.enable_set, 0xFFFFu, kCommonBits) ||
                !rail_write(static_cast<uint16_t>(r.mode_set + 2u), 0xFFFFu, kCommonBits) ||
                !rail_write(r.control, kRailLowPower, kRailLowPower) || !voltage(r) ||
                !rail_write(r.control, kRailEnable, kRailEnable))
                return false;
            bus_.us(kRailSettleUs);
            return true;
        };
        return one(kVcn18) && one(kVcn13);
    }

    /* 3.3 V for the transmitters. The hardware switches them with its clock request; only the permission is ours. Linux
     * leaves another voltage behind, and it is only changed while the rail is not permitted. */
    bool radio_rails(Radio radio, bool want) noexcept {
        const bool shared = has(other(radio));
        const auto forbid = [&](const Rail &r, uint16_t bits) {
            return rail_write(static_cast<uint16_t>(r.enable_set + 2u), 0xFFFFu, bits);
        };
        const auto permit = [&](const Rail &r, uint16_t bits) {
            return voltage(r) && rail_write(r.enable_set, 0xFFFFu, bits) &&
                   rail_write(static_cast<uint16_t>(r.mode_set + 2u), 0xFFFFu, bits) &&
                   rail_write(r.control, kRailLowPower, 0u);
        };
        const bool wifi = radio == Radio::Wifi;
        if (!want) {
            const bool a = shared || forbid(kVcn33a, kRailABits);
            return (!wifi || forbid(kVcn33b, kRailBBits)) && a;
        }
        if (!shared && (!forbid(kVcn33a, kRailABits) || !permit(kVcn33a, kRailABits))) return false;
        if (wifi && (!forbid(kVcn33b, kRailBBits) || !permit(kVcn33b, kRailBBits))) return false;
        bus_.us(kRailSettleUs);
        return true;
    }

    /* Writes to kPowerControl may be ignored without this, also the ones that switch off what others switched on. */
    void open_power_registers() noexcept { change(bus_, 0x10006000u, 0xFFFF0001u, 0x0B160001u); }

    void pins(bool want) noexcept {
        change(bus_, 0x10005450u, 0xFFFF0000u, want ? 0x11110000u : 0u);
        change(bus_, 0x10005460u, 0x0FFFFFFFu, want ? 0x01111111u : 0u);
        if (want) {
            change(bus_, 0x11EA0000u, 0x3FFF8u, 0u);
            change(bus_, 0x11EA0000u, 0x38FF8u, 0x8248u);
        }
        bus_.wr(want ? 0x11EA0058u : 0x11EA0078u, 0x4800u);
        bus_.wr(want ? 0x11EA0074u : 0x11EA0054u, 0x4800u);
    }

    void reset_line(bool held) noexcept {
        const uint32_t now = bus_.rd(0x10007018u) & 0x00FFFFFFu;
        bus_.wr(0x10007018u, 0x88000000u | (held ? now | bit(9) : now & ~bit(9)));
    }

    /* Null, or the step that failed. */
    const char *power_infra() noexcept {
        const auto set = [&](uint32_t at, uint32_t b, uint32_t tries, uint32_t every, bool level) {
            return poll(bus_, tries, every, [&] { return ((bus_.rd(at) & b) != 0u) == level; });
        };
        open_power_registers();
        change(bus_, kHostClock, bit(0), bit(0));
        change(bus_, kPowerControl, bit(2), bit(2));
        if (!set(kPowerStatus, bit(1), 10u, 500u, true)) return "first power switch";
        change(bus_, kPowerControl, bit(3), bit(3));
        if (!set(kPowerStatus2, bit(1), 10u, 500u, true)) return "second power switch";
        change(bus_, kPowerControl, bit(4), 0u);
        bus_.us(1u);
        change(bus_, kPowerControl, bit(1), 0u);
        reset_line(false);
        change(bus_, kPowerControl, bit(0), bit(0));
        bus_.us(500u);
        bus_.wr(0x10001718u, 0x2u);
        if (!set(kBusSleepRx, bit(2), 100u, 500u, false)) return "bus, receive side";
        bus_.wr(0x100012A4u, 0x4000u);
        bus_.wr(0x100012A4u, 0x2000u);
        if (!set(kBusSleepTx, bit(13), 100u, 500u, false)) return "bus, send side";
        bus_.ms(6u); /* the crystal */
        if (!set(kSleepStatus, bit(5), 10u, 1000u, false)) return "still asleep";
        if (!poll(bus_, 10u, 20000u, [&] { return bus_.rd(kInfraId) == kInfraIdValue; }))
            return "conn_infra's id";
        return nullptr;
    }

    const char *configure(Radio radio) noexcept {
        change(bus_, 0x18060124u, bit(0), 0u);
        change(bus_, 0x180601C4u, 0xFFFFFu, kFirmwareMemory >> 16);
        for (const uint32_t at : kFirmwareShares)
            change(bus_, at, 0xFFFFFu, 0x01000u);
        for (uint32_t at = kSysram; at < kSysram + kSysramBytes; at += 4u)
            bus_.wr(at, 0u);
        bus_.wr(kSysram + 0x2820u, bus_.rd(0x18001818u));
        apply(bus_, kDigital);
        bus_.wr(kRadiosOn, mask(radio));
        sleep_commands();
        if (const char *const failed = radio_chip()) return failed;
        calibrate_front_end();
        if (!chip_write(0x070u, 0x5u)) return "radio chip after the front end";
        apply(bus_, kPll);
        apply(bus_, kLowPowerBefore);
        /* The wake request before the hardware may sleep; configure_radios() is also for a radio that joins later. */
        if (!wake(radio)) return "wake request";
        const bool ok = radio_clock_masks();
        apply(bus_, kLowPowerMiddle);
        infra_masks();
        apply(bus_, kLowPowerLast);
        release(radio);
        return ok ? nullptr : "radio chip clock";
    }

    bool add_radio(Radio radio) noexcept {
        const Radio running = other(radio);
        if (!wake(running)) return false;
        change(bus_, kRadiosOn, mask(radio), mask(radio));
        const bool ok = configure_radios() && radio_rails(radio, true);
        if (ok)
            radios_ |= mask(radio);
        else
            change(bus_, kRadiosOn, mask(radio), 0u), (void)configure_radios(),
                (void)radio_rails(radio, false);
        release(running);
        return ok;
    }

    /* What depends on which radios are on, from kRadiosOn. */
    bool configure_radios() noexcept {
        sleep_commands();
        const bool ok = radio_clock_masks();
        infra_masks();
        return ok;
    }
    bool bluetooth_only() noexcept { return bus_.rd(kRadiosOn) == mask(Radio::Bluetooth); }
    void sleep_commands() noexcept {
        apply(bus_, kSleepCommands, kSleepCommandBase);
        if (bluetooth_only())
            apply(bus_, kSleepBluetoothOnly, kSleepCommandBase);
        else
            apply(bus_, kSleepWithWifi, kSleepCommandBase);
    }
    bool radio_clock_masks() noexcept {
        const bool bt = bluetooth_only();
        bool ok = clock_vote(kInfraVote, true) && take(kSemSpi);
        if (ok) {
            ok = spi_change(0xA18u, 0xC180u, bt ? 0x100u : 0xC180u) &&
                 spi_change(0xA1Cu, 0xF0FF0080u, bt ? 0x70FF0000u : 0x50550080u);
            give(kSemSpi);
        }
        return clock_vote(kInfraVote, false) && ok;
    }
    void infra_masks() noexcept {
        const uint32_t want = (bus_.rd(kRadiosOn) & mask(Radio::Bluetooth)) != 0u ? 0x42540080u : 0x42540000u;
        if ((bus_.rd(0x18000008u) & 0x80u) != (want & 0x80u)) change(bus_, 0x18000008u, 0xFFFF0080u, want);
        bus_.wr(kHangDetector, kHangDetectorValue);
        change(bus_, 0x18001B00u, 7u, 0u);
    }

    /* The MT6635: strap, reset, id, fuses, trim. */
    const char *radio_chip() noexcept {
        bus_.wr(0x10005054u, 0x00100000u);
        bus_.wr(0x10005154u, 0x00100000u);
        change(bus_, 0x10005460u, 0x70000u, 0u); /* the strap says which crystal it has */
        change(bus_, 0x18001900u, bit(0), bit(0));
        uint32_t id = 0u;
        const bool read = chip_read(0x02Cu, id);
        const char *failed = !read                ? "radio chip does not answer"
                             : id != kRadioChipId ? "unknown radio chip"
                                                  : nullptr;
        if (failed) {
            MT6893_RADIO_LOG(bus_, "radio chip id %#x\n", id);
        } else {
            bus_.wr(kSysram + 0x2800u, id);
            bool ok = chip_write(0x064u, 0x7700u) && chip_write(0x0BCu, 0x21u);
            change(bus_, 0x1800400Cu, 0x80FFu, 0u);
            bus_.wr(0x18002018u, 0x50305A00u);
            ok = ok && fuses();
            change(bus_, 0x18002004u, 3u << 16, 3u << 16);
            for (const Step &s : kRadioChip)
                ok = ok && chip_write(s.at, s.value);
            if (!ok) failed = "radio chip setup";
        }
        change(bus_, 0x10005460u, 0x70000u, 0x10000u);
        return failed;
    }

    bool fuses() noexcept {
        uint32_t v = 0u;
        if (!chip_read(0x108u, v) || !chip_write(0x108u, v & ~bit(30))) return false;
        v = (v & ~(0x43FF00C0u)) | bit(30);
        if (!chip_write(0x108u, v)) return false;
        if (!poll(bus_, 70u, 30u, [&] { return chip_read(0x108u, v) && (v & bit(30)) == 0u; })) return false;
        if ((v & bit(29)) == 0u) return true; /* nothing burnt: the chip's own values stay */
        uint32_t words[4] = {};
        for (unsigned i = 0u; i < 4u; ++i) {
            if (!chip_read(0x130u + i * 4u, words[i])) return false;
            bus_.wr(kSysram + 0x2804u + i * 4u, words[i]);
        }
        const uint32_t trim = words[1];
        bool ok = true;
        if ((trim & bit(7)) != 0u) {
            ok = chip_change(0x034u, 0xF000u, field(trim, 6u, 3u) << 12) &&
                 chip_change(0x038u, 7u << 23, field(trim, 2u, 0u) << 23);
        }
        if ((trim & bit(15)) != 0u) ok = ok && chip_change(0x038u, 3u << 26, field(trim, 14u, 13u) << 26);
        return ok;
    }

    void calibrate_front_end() noexcept {
        constexpr uint32_t k = 0x18003000u;
        apply(bus_, kFrontEnd);
        change(bus_, k, bit(0), bit(0));
        bus_.us(60u);
        change(bus_, k, bit(0), 0u);
        change(bus_, k + 8u, bit(21), bit(21));
        bus_.us(30u);
        change(bus_, k + 8u, bit(20), bit(20));
        bus_.us(60u);
        for (unsigned b = 21u; b >= 17u; --b)
            change(bus_, k, bit(b), bit(b));
        bus_.us(800u);
        for (unsigned b = 21u; b >= 17u; --b)
            change(bus_, k, bit(b), 0u);
        change(bus_, k + 8u, bit(21), 0u);
        change(bus_, k + 8u, bit(20), 0u);
    }

    /* Hardware semaphores, shared with the firmwares. */
    bool take(unsigned n) noexcept {
        if (poll(bus_, 1000u, 1u, [&] { return (bus_.rd(0x18072000u + n * 4u) & 1u) != 0u; })) return true;
        MT6893_RADIO_LOG(bus_, "semaphore %u is not given back\n", n);
        return false;
    }
    void give(unsigned n) noexcept { bus_.wr(0x18072200u + n * 4u, 1u); }

    /* The serial link to the radio chip; the caller has kSemSpi. */
    static constexpr uint32_t kSpi = 0x18004000u;
    bool spi_idle() noexcept {
        return poll(bus_, 100u, 50u, [&] { return (bus_.rd(kSpi) & bit(5)) == 0u; });
    }
    bool spi_read(uint32_t at, uint32_t &value) noexcept {
        if (!spi_idle()) return false;
        bus_.wr(kSpi + 0x50u, 0xB000u + at);
        bus_.wr(kSpi + 0x54u, 0u);
        if (!spi_idle()) return false;
        value = bus_.rd(kSpi + 0x58u);
        return true;
    }
    bool spi_write(uint32_t at, uint32_t value) noexcept {
        if (!spi_idle()) return false;
        bus_.wr(kSpi + 0x50u, 0xA000u + at);
        bus_.wr(kSpi + 0x54u, value);
        return spi_idle();
    }
    bool spi_change(uint32_t at, uint32_t bits, uint32_t value) noexcept {
        uint32_t v = 0u;
        return spi_read(at, v) && spi_write(at, (v & ~bits) | (value & bits));
    }
    bool chip_write(uint32_t at, uint32_t value) noexcept {
        if (!take(kSemSpi)) return false;
        const bool ok = spi_write(at, value);
        give(kSemSpi);
        return ok;
    }
    bool chip_change(uint32_t at, uint32_t bits, uint32_t value) noexcept {
        if (!take(kSemSpi)) return false;
        const bool ok = spi_change(at, bits, value);
        give(kSemSpi);
        return ok;
    }

    static constexpr uint32_t kFirmwareShares[3] = {0x180601D4u, 0x180601D8u, 0x180601DCu};
    static constexpr Step kRadioChip[] = {{0x070, ~0u, 0x80000000}, {0x380, ~0u, 0x000E8002},
                                          {0x390, ~0u, 0x000E8002}, {0xA18, ~0u, 0xF6E8FFF5},
                                          {0xA1C, ~0u, 0x55555FFF}, {0x384, ~0u, 0x2008},
                                          {0x394, ~0u, 0x2008}};

    Bus &bus_;
    bool on_ = false, left_on_ = false; /* left_on_: the last switch-off did not work */
    bool was_off_ = false;
    uint64_t off_at_us_ = 0u;
    uint32_t rest_ms_ = kOffMs;
    uint32_t radios_ = 0u;
    uint32_t wakes_[2] = {};
    uint32_t bus_clocks_ = 0u;
};

/* A wake request for as long as this lives. */
template <class Bus> class Awake {
  public:
    Awake(Power<Bus> &power, Radio radio) noexcept : power_(power), radio_(radio), ok_(power.wake(radio)) {}
    ~Awake() noexcept {
        if (ok_) power_.release(radio_);
    }
    Awake(const Awake &) = delete;
    Awake &operator=(const Awake &) = delete;
    explicit operator bool() const noexcept { return ok_; }

  private:
    Power<Bus> &power_;
    Radio radio_;
    bool ok_;
};

/* The way from what Linux left running to no power at all. Its DMA must be quiet first: a transfer that is cut in the
 * middle can block the bus. False: something stays on, and the subsystem must not be used. */
template <class Bus> bool switch_off_linux(Bus &bus, Power<Bus> &power) noexcept {
    Subsystem<Bus> chip(bus);
    if (chip.look() && chip.firmware_ready()) {
        if (!chip.wake() || !chip.own()) {
            MT6893_RADIO_LOG(bus, "no answer: switching it off as it is\n");
        } else if (!chip.stop_dma()) {
            MT6893_RADIO_LOG(bus, "the DMA does not stop. Subsystem and rails stay on, as Linux left them\n");
            return false;
        }
    }
    MT6893_RADIO_LOG(bus, "switching off what Linux left\n");
    return power.force_off(); /* switch_on() waits */
}

} // namespace malum::mt6893_connsys

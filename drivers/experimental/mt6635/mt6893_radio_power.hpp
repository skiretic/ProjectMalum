// SPDX-License-Identifier: MIT
//
// Supplies, power and common start of the MT6893 radio subsystem: everything
// that Wi-Fi and Bluetooth have in common. The first radio that is switched on
// starts it, the last one ends it.
//
// Freestanding C++20, header only, no global state. The caller holds one lock
// around every call, which includes the constructor and the destructor of
// Awake. Calls may sleep.
//
// How the hard limits are kept:
//  - Power chip: a write names its register, mask and value as template
//    arguments, and a static_assert compares them with the list of allowed
//    writes. No caller's value and no value read from the hardware can get in.
//  - Voltages: the only functions that switch on or permit a supply read its
//    voltage back right before each attempt.
//  - Everything else that is written goes through such a list, too.
//  - 0x18......: the accessors do nothing unless this object has opened the bus
//    itself, and nothing behind the host window unless a wake request is held.
#ifndef MALUM_MT6893_RADIO_POWER_HPP
#define MALUM_MT6893_RADIO_POWER_HPP

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6893_radio_power {

enum class Radio : uint8_t { Bluetooth, Wifi };

// Votes for the clock of the radio chip.
inline constexpr uint32_t kVoteHost = 4;
inline constexpr uint32_t kVoteBluetooth = 5;
inline constexpr uint32_t kVoteWifi = 6;

// The watch for a hanging bus.
inline constexpr uint32_t kBusWatchAddress = 0x1800F000;
inline constexpr uint32_t kBusWatchValue = 0x32C8001C;

// Memory for notes that is shared with the firmwares.
inline constexpr uint32_t kNotesAddress = 0x18050000;
inline constexpr uint32_t kNotesBytes = 0x4000;

namespace detail {

constexpr uint32_t bit(uint32_t n) {
    return uint32_t{1} << n;
}
inline constexpr uint32_t kWhole = 0xFFFFFFFF;

// ---------------------------------------------------------------- power chip

struct Supply {
    char name;
    uint16_t control, state;
    uint16_t lines_set;                           // the hardware may switch it
    uint16_t lines_clear;                         // 0: must not be written
    uint16_t way_clear;                           // cleared: off when nobody asks
    uint16_t lines;                               // the bits for the three above
    uint16_t voltage, voltage_mask, voltage_code; // 0: fixed
};

inline constexpr Supply kA{'A', 0x1C2E, 0x1C32, 0x1C36, 0, 0x1C3E, 0x00F0, 0, 0, 0};
inline constexpr Supply kB{'B', 0x1C1C, 0x1C20, 0x1C24, 0, 0x1C2C, 0x00F0, 0x202E, 0x0F0F, 0x0400};
inline constexpr Supply kC{'C', 0x1BE2, 0x1BE6, 0x1BEA, 0x1BEC, 0x1BF2, 0x0060, 0x1F98, 0x0F00, 0x0D00};
inline constexpr Supply kD{'D', 0x1C08, 0x1C0C, 0x1C10, 0x1C12, 0x1C18, 0x0040, 0x1F9C, 0x0F00, 0x0D00};

inline constexpr uint16_t kSoftwareOn = 1;
inline constexpr uint16_t kSoftwareLowPower = 2;

// The converter in front of B. Read only.
inline constexpr uint16_t kVs2 = 0x18B4;
inline constexpr uint16_t kVs2Mask = 0x7F, kVs2Lowest = 0x2C, kVs2Highest = 0x35;

struct PmicBits {
    uint16_t reg, mask, value;
};
struct PmicWord {
    uint16_t reg, value;
};

// The complete list of what may be written to the power chip. It is spelled out
// and not made from the table above, so that a slip there does not compile.
inline constexpr PmicBits kPmicBits[] = {
    {0x1C2E, 1, 0},           {0x1C2E, 1, 1},           {0x1C2E, 2, 2},           {0x1C1C, 1, 0},
    {0x1C1C, 1, 1},           {0x1C1C, 2, 2},           {0x1BE2, 2, 0},           {0x1C08, 2, 0},
    {0x202E, 0x0F0F, 0x0400}, {0x1F98, 0x0F00, 0x0D00}, {0x1F9C, 0x0F00, 0x0D00},
};
inline constexpr PmicWord kPmicWords[] = {
    {0x1C36, 0x00F0}, {0x1C3E, 0x00F0}, {0x1C24, 0x00F0}, {0x1C2C, 0x00F0}, {0x1BEA, 0x0060},
    {0x1BEC, 0x0060}, {0x1BF2, 0x0060}, {0x1C10, 0x0040}, {0x1C12, 0x0040}, {0x1C18, 0x0040},
};

consteval bool pmic_allowed(uint16_t reg, uint16_t mask, uint16_t value) {
    for (const auto &e : kPmicBits)
        if (e.reg == reg && e.mask == mask && e.value == value) return true;
    return false;
}
consteval bool pmic_allowed(uint16_t reg, uint16_t value) {
    for (const auto &e : kPmicWords)
        if (e.reg == reg && e.value == value) return true;
    return false;
}

// ------------------------------------------------------------ 32-bit registers

struct Bits {
    uint32_t at, bits;
};
struct Value {
    uint32_t at, bits, value;
};

// Registers where a one does something and a zero nothing.
inline constexpr Bits kStrobes[] = {
    {0x100012A0, bit(13) | bit(14)},
    {0x100012A4, bit(13) | bit(14)},
    {0x10001714, bit(1)},
    {0x10001718, bit(1)},
    {0x10005054, bit(20)},
    {0x10005058, bit(20)},
    {0x10005154, bit(20)},
    {0x10005158, bit(20)},
    {0x11EA0054, bit(14) | bit(11)},
    {0x11EA0058, bit(14) | bit(11)},
    {0x11EA0074, bit(14) | bit(11)},
    {0x11EA0078, bit(14) | bit(11)},
};

// Registers with the bits that are ours in them.
inline constexpr Bits kWritable[] = {
    {0x10005450, 0xFFFF0000},
    {0x10005460, 0x0FFFFFFF},
    {0x10006000, 0xFFFF0001},
    {0x10006304, 0x1F},
    {0x10007018, 0xFF000000 | bit(9)},
    {0x1020E504, bit(0)},
    {0x11EA0000, 0x0003FFF8},
    // Host window.
    {0x18060124, bit(0)},
    {0x18060184, 7u << 9},
    {0x180601A4, bit(0)},
    {0x180601A8, bit(0)},
    {0x180601C4, 0xFFFFF},
    {0x180601D4, 0xFFFFF},
    {0x180601D8, 0xFFFFF},
    {0x180601DC, 0xFFFFF},
    // Common part.
    {0x18000008, 0xFFFF0000 | bit(7)},
    {0x18000038, kWhole},
    {0x1800003C, kWhole},
    {0x18000050, kWhole},
    {0x18000054, kWhole},
    {0x18000090, kWhole},
    {0x180010F0, 0x1B},
    {0x18001834, 0x71},
    {0x18001838, bit(15)},
    {0x18001840, bit(15)},
    {0x18001848, bit(15)},
    {0x18001850, bit(15)},
    {0x1800183C, kWhole},
    {0x18001844, kWhole},
    {0x1800184C, kWhole},
    {0x18001854, kWhole},
    {0x18001860, 0xF201},
    {0x18001900, 3},
    {0x18001A00, bit(28) | bit(23)},
    {0x18001B00, 7},
    {0x18001C00, bit(0) | (0x7FFu << 4) | bit(18)},
    {0x18002004, 3u << 16},
    {0x18002018, kWhole},
    {0x1800400C, bit(15) | 0xFF},
    {kBusWatchAddress, kWhole},
    // Front end.
    {0x18003000, (0x1Fu << 17) | bit(0)},
    {0x18003004, 0xCF},
    {0x18003008, 3u << 20},
    {0x180030F4, 0x7FFF7FFF},
    {0x18003010, kWhole},
    {0x18003018, kWhole},
    {0x18003040, kWhole},
    {0x18003058, kWhole},
    {0x18003078, kWhole},
    {0x18003094, kWhole},
    {0x18003100, kWhole},
    // Serial link.
    {0x18004050, kWhole},
    {0x18004054, kWhole},
};

inline constexpr uint32_t kSleepCommands = 0x18005000;

consteval bool may_write(uint32_t at, uint32_t bits) {
    for (const auto &e : kWritable)
        if (e.at == at) return (bits & ~e.bits) == 0;
    return at >= kNotesAddress && at < kNotesAddress + kNotesBytes && at % 4 == 0;
}
consteval bool may_strobe(uint32_t at, uint32_t bits) {
    for (const auto &e : kStrobes)
        if (e.at == at) return bits != 0 && (bits & ~e.bits) == 0;
    return false;
}

constexpr bool in_subsystem(uint32_t at) {
    return (at >> 24) == 0x18;
}
constexpr bool in_host_window(uint32_t at) {
    return (at >> 12) == 0x18060;
}

// Settings that never change while the subsystem is on. No order is known to
// matter; they stand here by address.
inline constexpr Value kHostSettings[] = {
    {0x18060124, bit(0), 0},        // a good read can't be mistaken for the pattern
    {0x18060184, 7u << 9, 7u << 9}, // guards against accesses while it falls asleep
    {0x180601C4, 0xFFFFF, 0x8FB0},  // memory for the firmware
    {0x180601D4, 0xFFFFF, 0x01000}, {0x180601D8, 0xFFFFF, 0x01000}, {0x180601DC, 0xFFFFF, 0x01000},
};
inline constexpr Value kCommonSettings[] = {
    {0x18000038, kWhole, 0},          {0x1800003C, kWhole, 0xFF},       {0x18000050, kWhole, 0},
    {0x18000054, kWhole, 1},          {0x18000090, kWhole, 6},          {0x180010F0, 0x1B, 0x1B},
    {0x18002004, 3u << 16, 3u << 16}, {0x18002018, kWhole, 0x50305A00}, {0x1800400C, bit(15) | 0xFF, 0},
};
inline constexpr Value kFrontSettings[] = {
    {0x18003010, kWhole, 0},          {0x18003018, kWhole, 0x144B0160}, {0x18003040, kWhole, 0x10990C13},
    {0x18003058, kWhole, 0xCD258051}, {0x18003078, kWhole, 0xC5258251}, {0x18003094, kWhole, 0xC5258251},
    {0x18003100, kWhole, 0x10990C13},
};
// These wait until the front end has adjusted itself, which has only ever run
// without them: times and "ready" of the crystal, the bus clock, and the PLLs
// that start by themselves with their times.
inline constexpr Value kLateSettings[] = {
    {0x18001838, bit(15), 0},
    {0x1800183C, kWhole, 0x02080706},
    {0x18001840, bit(15), 0},
    {0x18001844, kWhole, 0x02080706},
    {0x18001848, bit(15), 0},
    {0x1800184C, kWhole, 0x02080706},
    {0x18001850, bit(15), 0},
    {0x18001854, kWhole, 0x02080706},
    {0x18001A00, bit(28) | bit(23), bit(28)},
    {0x18003004, 0xCF, (1u << 6) | (3u << 2) | 3u},
    {0x180030F4, 0x7FFF7FFF, (0x314u << 16) | 0x521u},
};

consteval bool all_writable(const Value *v, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (!may_write(v[i].at, v[i].bits) || (v[i].value & ~v[i].bits)) return false;
    return true;
}
static_assert(all_writable(kHostSettings, sizeof kHostSettings / sizeof(Value)));
static_assert(all_writable(kCommonSettings, sizeof kCommonSettings / sizeof(Value)));
static_assert(all_writable(kFrontSettings, sizeof kFrontSettings / sizeof(Value)));
static_assert(all_writable(kLateSettings, sizeof kLateSettings / sizeof(Value)));

// What the hardware sends to the radio chip when it falls asleep or wakes.
struct Command {
    uint32_t offset, bits, value, bluetooth_only;
};
inline constexpr Command kCommands[] = {
    {0x04, 0x1F, 8, 8},
    {0x10, 0xFFFF, 0xA03C, 0xA03C},
    {0x14, 0xFFFF, 0xA03C, 0xA03C},
    {0x18, 0xFFFF, 0xAA18, 0xAA18},
    {0x1C, 0xFFFF, 0xAA18, 0xAA18},
    {0x20, 0xFFFF, 0xA0C8, 0xA0C8},
    {0x24, 0xFFFF, 0xAA00, 0xAA00},
    {0x28, 0xFFFF, 0xA0B4, 0xA0B4},
    {0x2C, 0xFFFF, 0xA34C, 0xA34C},
    {0x30, kWhole, 0, 0},
    {0x34, kWhole, 0, 0},
    {0x38, kWhole, 0x74E0FFF5, 0x74E03F75},
    {0x3C, kWhole, 0x76E8FFF5, 0x76E83F75},
    {0x40, kWhole, 0, 0},
    {0x44, kWhole, 0xFFFFFFFF, 0xFFFFFFFF},
    {0x48, kWhole, 0x19, 0x19},
    {0x4C, kWhole, 0x00010400, 0x00010400},
    {0x50, kWhole, 0x57400000, 0x57400000},
    {0x54, kWhole, 0x57400000, 0x57400000},
    {0x58, kWhole, 0x44E0FFF5, 0x44E03F75},
    {0x5C, kWhole, 0x44E0FFF5, 0x44E03F75},
    {0x60, kWhole, 1, 1},
    {0x64, kWhole, 0, 0},
    {0x68, kWhole, 0x00040019, 0x00040019},
    {0x6C, kWhole, 0x00410440, 0x00410440},
    {0x70, kWhole, 0x0AF40A04, 0x0AF40A04},
    {0x74, kWhole, 0x00A00090, 0x00A00090},
    {0x78, kWhole, 0x009C008C, 0x009C008C},
    {0x7C, 0xFFF, 0xA08, 0xA08},
    {0x80, 0xFFF, 0x094, 0x094},
    {0x84, 0xFFF, 0x02C, 0x02C},
    {0x88, kWhole, 0x0AFC0A0C, 0x0AFC0A0C},
    {0x8C, 0xFFF, 0x0F0, 0x0F0},
    {0x90, 0xFFF, 0x0F4, 0x0F4},
    {0x94, 0xFFF, 0x0FC, 0x0FC},
    {0x98, 0xFFF, 0x0F8, 0x0F8},
};

// Registers of the radio chip that may be written, with our bits.
inline constexpr Bits kChipWritable[] = {
    {0x034, 0xF000}, {0x038, 0x0F800000}, {0x064, kWhole},
    {0x070, kWhole}, {0x0BC, kWhole},     {0x108, bit(30) | bit(29) | (0x3FFu << 16) | (3u << 6)},
    {0x380, kWhole}, {0x384, kWhole},     {0x390, kWhole},
    {0x394, kWhole}, {0xA18, kWhole},     {0xA1C, kWhole},
};
consteval bool chip_may_write(uint32_t reg, uint32_t bits) {
    for (const auto &e : kChipWritable)
        if (e.at == reg) return (bits & ~e.bits) == 0;
    return false;
}

inline constexpr uint32_t kSubsystemNumber = 0x20010101;
inline constexpr uint32_t kChipNumber = 0x66358A11;

// Locks that are shared with the firmwares.
enum class Shared : uint32_t { Link = 11, Votes = 19, Plls = 20 };

} // namespace detail

template <class Bus> class Awake;

template <class Bus> class Power {
  public:
    explicit constexpr Power(Bus &bus) : bus_(bus) {}
    Power(const Power &) = delete;
    Power &operator=(const Power &) = delete;

    // One more radio. True at once if it is on.
    bool switch_on(Radio radio) {
        if (has(radio)) return true;
        return radios_ == 0 ? start(radio) : join(radio);
    }

    // The radio's part goes; with the last one everything. False: something
    // stayed on, or the settings for the other radio could not be made. Calling
    // it again tries that again. The radio counts as gone in any case.
    bool switch_off(Radio radio) {
        if (has(radio)) return radios_ == radio_bit(radio) ? power_down(true) : leave(radio);
        if (radios_ != 0) return settle();
        return rest_state_ == Rest::LeftOn ? power_down(true) : true;
    }

    // For a subsystem that does not answer or that another system left on.
    // Never touches 0x18......
    bool force_off() { return power_down(true); }

    bool on() const { return radios_ != 0; }
    bool has(Radio radio) const { return (radios_ & radio_bit(radio)) != 0; }

    // The next start from "off" waits 500 ms instead of 50.
    void rest_longer() { rest_longer_ = true; }

    // A wake request, counted for each radio. The radio must be on.
    bool wake(Radio radio) {
        if (!has(radio) || !hold(radio)) return false;
        settle(); // what an earlier call had to leave undone; no part of this result
        return true;
    }
    void release(Radio radio) { drop(radio); }

    // Both PLLs by hand, counted. A false answer to bus_clocks(false) means that
    // this use still counts: call it again.
    bool bus_clocks(bool want) {
        if (!want && clock_users_ == 0) return true;
        if (!usable()) return false;
        if (want) {
            if (clock_users_ == UINT32_MAX) return false;
            if (clock_users_ == 0 && !plls_on(50)) return false;
            ++clock_users_;
            return true;
        }
        if (clock_users_ == 1 && !plls_off()) {
            bus_.log("radio power: PLLs stay on, their lock is taken; still counted\n");
            return false;
        }
        --clock_users_;
        return true;
    }

    // One of the three votes for the radio chip's clock. Needs a wake request.
    bool clock_vote(uint32_t vote_bit, bool want) {
        if (vote_bit < kVoteHost || vote_bit > kVoteWifi || !usable()) return false;
        if (!vote(vote_bit, want)) return false;
        owed_votes_ &= ~detail::bit(vote_bit);
        return true;
    }

    // A register of the radio chip. Needs a wake request.
    bool chip_read(uint32_t reg, uint32_t &value) {
        // More than 12 bits would run into the command in front of the number.
        if (reg > 0xFFF || !usable()) return false;
        HeldLock lock(*this, Shared::Link);
        return lock.held && link_read(reg, value);
    }

  private:
    friend class Awake<Bus>;
    using Supply = detail::Supply;
    using Shared = detail::Shared;

    // Unknown: nobody has looked yet; another system may have left it on.
    // LeftOn: we tried, and something stayed on.
    enum class Rest : uint8_t { Unknown, Off, LeftOn };

    static constexpr uint32_t radio_bit(Radio r) { return r == Radio::Bluetooth ? 1u : 8u; }
    static constexpr size_t index(Radio r) { return r == Radio::Bluetooth ? 0 : 1; }

    // ------------------------------------------------------------------- time

    uint64_t since(uint64_t then) {
        const uint64_t now = bus_.now_us();
        return now > then ? now - then : 0; // a clock that steps back must not shorten a pause
    }

    // Looks until `done` or until the time is over, and then once more: the
    // thread may have been away. The number of looks has a limit of its own, so
    // that this ends with a clock that stands still, too. Long waits sleep after
    // the first 50 looks.
    template <class F> bool poll(uint32_t limit_us, uint32_t step_us, F done) {
        const bool sleeps = limit_us >= 10'000;
        const uint32_t most = sleeps ? 51 + limit_us / 1000 : 1 + limit_us / step_us;
        const uint64_t start = bus_.now_us();
        for (uint32_t i = 0;; ++i) {
            const bool last = i >= most || since(start) >= limit_us;
            if (done()) return true;
            if (last) return false;
            if (sleeps && i >= 50)
                bus_.ms(1);
            else
                bus_.us(step_us);
        }
    }

    // The pause between off and on, measured from the moment of going off.
    bool rest() {
        const uint32_t need = rest_longer_ ? 500'000 : 50'000;
        for (int i = 0; i < 100; ++i) {
            const uint64_t gone = since(off_at_);
            if (gone >= need) {
                rest_longer_ = false;
                return true;
            }
            bus_.ms((need - static_cast<uint32_t>(gone) + 999) / 1000);
        }
        return false; // the clock doesn't run: better no start than one without a pause
    }

    // ------------------------------------------------------------- power chip

    bool pmic_get(uint16_t reg, uint16_t &value) {
        for (int i = 0; i < 3; ++i) {
            if (i) bus_.ms(2);
            if (bus_.pmic_read(reg, value)) return true;
        }
        return false;
    }

    static constexpr auto kNoGuard = [] { return true; };

    // Bits of a control or voltage register, read back. `guard` must agree right
    // before each attempt. Nothing is written if the bits are right already.
    template <uint16_t Reg, uint16_t Mask, uint16_t Want, class G = decltype(kNoGuard)>
    bool pmic_bits(G guard = kNoGuard) {
        static_assert(detail::pmic_allowed(Reg, Mask, Want), "not an allowed write");
        for (int i = 0; i < 3; ++i) {
            if (i) bus_.ms(2);
            if (!guard()) return false;
            uint16_t now = 0;
            if (!bus_.pmic_read(Reg, now)) continue;
            if ((now & Mask) == Want) return true;
            if (!bus_.pmic_update(now, Reg, Mask, Want)) continue;
            if (bus_.pmic_read(Reg, now) && (now & Mask) == Want) return true;
        }
        return false;
    }

    // A whole word for a set or clear register. These can't be read back.
    template <uint16_t Reg, uint16_t Word, class G = decltype(kNoGuard)> bool pmic_word(G guard = kNoGuard) {
        static_assert(detail::pmic_allowed(Reg, Word), "not an allowed write");
        for (int i = 0; i < 3; ++i) {
            if (i) bus_.ms(2);
            if (!guard()) return false;
            if (bus_.pmic_write(Reg, Word)) return true;
        }
        return false;
    }

    template <const Supply &S> bool voltage_right() {
        if constexpr (S.voltage == 0) {
            return true;
        } else {
            uint16_t now = 0;
            return pmic_get(S.voltage, now) && (now & S.voltage_mask) == S.voltage_code;
        }
    }

    // Only for a supply that is off and, for C and D, not permitted.
    template <const Supply &S> bool correct_voltage() {
        uint16_t old = 0;
        if (!pmic_get(S.voltage, old)) return false;
        if ((old & S.voltage_mask) == S.voltage_code) return true;
        bus_.log("radio power: voltage of supply %c changed, code %04x to %04x\n", S.name,
                 static_cast<unsigned>(old & S.voltage_mask), static_cast<unsigned>(S.voltage_code));
        return pmic_bits<S.voltage, S.voltage_mask, S.voltage_code>();
    }

    // A or B, which software switches.
    template <const Supply &S> bool supply_on() {
        // The order of the first three isn't known to matter.
        if (!pmic_word<S.lines_set, S.lines>() || !pmic_word<S.way_clear, S.lines>() ||
            !pmic_bits<S.control, detail::kSoftwareLowPower, detail::kSoftwareLowPower>())
            return false;
        if (!pmic_bits<S.control, detail::kSoftwareOn, detail::kSoftwareOn>(
                [this] { return voltage_right<S>(); }))
            return false;
        bus_.us(240);
        uint16_t state = 0;
        return pmic_get(S.state, state) && (state & 1);
    }
    template <const Supply &S> bool supply_off() {
        if (pmic_bits<S.control, detail::kSoftwareOn, 0>()) return true;
        bus_.log("radio power: supply %c stayed on, the power chip does not take the write\n", S.name);
        return false;
    }

    // C or D, which only the hardware switches.
    template <const Supply &S> bool permit() {
        // Low power by software would keep the transmitters short of current.
        if (!pmic_bits<S.control, detail::kSoftwareLowPower, 0>() || !pmic_word<S.way_clear, S.lines>())
            return false;
        return pmic_word<S.lines_set, S.lines>([this] { return open_ && voltage_right<S>(); });
    }
    template <const Supply &S> bool forbid() {
        if (pmic_word<S.lines_clear, S.lines>()) return true;
        bus_.log("radio power: supply %c is still permitted, the power chip does not take the write\n",
                 S.name);
        return false;
    }

    // Is this a state that we know? Reads only.
    bool state_known() {
        if (!(get<0x10006504>() & 1)) return refuse("the supplies don't follow the hardware");
        uint16_t v = 0;
        if (!pmic_get(detail::kVs2, v)) return refuse("no answer from the power chip");
        v &= detail::kVs2Mask;
        if (v < detail::kVs2Lowest || v > detail::kVs2Highest) return refuse("VS2 is out of its range");
        if (!pmic_get(detail::kC.control, v)) return refuse("no answer from the power chip");
        if (v & detail::kSoftwareOn) return refuse("supply C is held on by software");
        if (!pmic_get(detail::kD.control, v)) return refuse("no answer from the power chip");
        if (v & detail::kSoftwareOn) return refuse("supply D is held on by software");
        return true;
    }
    bool refuse(const char *why) {
        bus_.log("radio power: start refused: %s\n", why);
        return false;
    }

    // -------------------------------------------------------------- registers

    bool requested() const { return (holds_[0] | holds_[1]) != 0; }

    bool reachable(uint32_t at) const {
        return !detail::in_subsystem(at) || (open_ && (detail::in_host_window(at) || requested()));
    }
    // The only two places with an access to a 32-bit register.
    uint32_t load(uint32_t at) { return reachable(at) ? bus_.rd(at) : 0; }
    void store(uint32_t at, uint32_t value) {
        if (reachable(at)) bus_.wr(at, value);
    }
    void merge(uint32_t at, uint32_t bits, uint32_t value) {
        store(at, bits == detail::kWhole ? value : (load(at) & ~bits) | value);
    }

    template <uint32_t At> uint32_t get() { return load(At); }

    template <uint32_t At, uint32_t Mask> void put(uint32_t value) {
        static_assert(detail::may_write(At, Mask), "not ours to write");
        merge(At, Mask, value & Mask);
    }
    template <uint32_t At, uint32_t Mask> void strobe() {
        static_assert(detail::may_strobe(At, Mask), "not ours to write");
        store(At, Mask);
    }
    template <size_t N> void put_all(const detail::Value (&list)[N]) {
        for (const auto &e : list)
            merge(e.at, e.bits, e.value);
    }

    void hold_reset(bool in_reset) {
        // Bits 31:24 are a key. The other bits are resets of other blocks.
        const uint32_t others = get<0x10007018>() & 0x00FFFFFF & ~detail::bit(9);
        store(0x10007018, others | 0x88000000 | (in_reset ? detail::bit(9) : 0));
    }

    // Seen from outside of the subsystem only.
    bool works() {
        return (get<0x1000616C>() & 2) && !(get<0x10001228>() & detail::bit(13)) &&
               !(get<0x10001724>() & 4) && (get<0x1020E504>() & 1);
    }
    bool usable() { return open_ && requested() && works(); }

    // ---------------------------------------------------------- wake requests

    void request(Radio r, bool want) {
        if (r == Radio::Wifi)
            put<0x180601A4, 1>(want);
        else
            put<0x180601A8, 1>(want);
    }
    bool awake() {
        return poll(10'000, 10, [this] { return !(get<0x18060184>() & detail::bit(5)); });
    }
    bool hold(Radio r) {
        uint32_t &count = holds_[index(r)];
        if (!open_ || count == UINT32_MAX || !works()) return false;
        if (count++ == 0) request(r, true);
        if (awake() && get<0x18001000>() == detail::kSubsystemNumber) return true;
        drop(r);
        return false;
    }
    void drop(Radio r) {
        uint32_t &count = holds_[index(r)];
        if (count == 0 || --count != 0) return;
        if (open_ && works()) request(r, false);
    }

    // ------------------------------------------- locks shared with the firmware

    struct HeldLock {
        Power &power;
        const uint32_t offset;
        const bool held;
        HeldLock(Power &p, Shared lock)
            : power(p), offset(4 * static_cast<uint32_t>(lock)),
              held(p.poll(1000, 1, [this] { return (power.load(0x18072000 + offset) & 1) != 0; })) {}
        ~HeldLock() {
            if (held) power.store(0x18072200 + offset, 1);
        }
        HeldLock(const HeldLock &) = delete;
        HeldLock &operator=(const HeldLock &) = delete;
    };

    // ------------------------------------------------------------- radio chip

    bool link_idle() {
        return poll(5000, 5, [this] { return !(get<0x18004000>() & detail::bit(5)); });
    }
    // Both need the lock of the link.
    bool link_read(uint32_t reg, uint32_t &value) {
        if (!link_idle()) return false;
        put<0x18004050, detail::kWhole>(0xB000 + reg);
        put<0x18004054, detail::kWhole>(0);
        if (!link_idle()) return false;
        value = get<0x18004058>();
        return true;
    }
    bool link_write(uint32_t reg, uint32_t value) {
        if (!chip_known_ || !link_idle()) return false;
        put<0x18004050, detail::kWhole>(0xA000 + reg);
        put<0x18004054, detail::kWhole>(value);
        return link_idle(); // it has arrived: what follows may depend on it
    }
    template <uint32_t Reg, uint32_t Mask = detail::kWhole> bool chip_put(uint32_t value) {
        static_assert(detail::chip_may_write(Reg, Mask), "not ours to write");
        HeldLock lock(*this, Shared::Link);
        if (!lock.held) return false;
        uint32_t old = 0;
        if (Mask != detail::kWhole && !link_read(Reg, old)) return false;
        return link_write(Reg, (old & ~Mask) | (value & Mask));
    }

    // Reads its number. The sheet names no time between the end of its reset and
    // the first transfer, so a wrong number gets a few more looks.
    bool identify_chip() {
        uint32_t number = 0;
        for (int i = 0; i < 5; ++i) {
            if (i) bus_.ms(1);
            if (!chip_read(0x02C, number)) return false;
            if (number == detail::kChipNumber) {
                chip_known_ = true;
                put<0x18052800, detail::kWhole>(number);
                return true;
            }
        }
        bus_.log("radio power: radio chip %08x is not supported\n", static_cast<unsigned>(number));
        return false;
    }

    // The words belong to one chip: they are noted for the firmwares, never logged.
    bool trim_from_fuses() {
        using detail::bit;
        if (!chip_put<0x108, bit(30) | bit(29) | (0x3FFu << 16) | (3u << 6)>(bit(30))) return false;
        uint32_t status = bit(30);
        for (int i = 0; i < 70 && (status & bit(30)); ++i) {
            bus_.us(30);
            if (!chip_read(0x108, status)) return false;
        }
        if (status & bit(30)) return false;
        if (!(status & bit(29))) {
            bus_.log("radio power: no valid fuses, the radio chip keeps its own trim\n");
            return true;
        }
        uint32_t first = 0, second = 0, third = 0, fourth = 0;
        if (!chip_read(0x130, first) || !chip_read(0x134, second) || !chip_read(0x138, third) ||
            !chip_read(0x13C, fourth))
            return false;
        put<0x18052804, detail::kWhole>(first);
        put<0x18052808, detail::kWhole>(second);
        put<0x1805280C, detail::kWhole>(third);
        put<0x18052810, detail::kWhole>(fourth);
        if ((second & bit(7)) && (!chip_put<0x034, 0xF000>(((second >> 3) & 0xF) << 12) ||
                                  !chip_put<0x038, 7u << 23>((second & 7) << 23)))
            return false;
        return !(second & bit(15)) || chip_put<0x038, 3u << 26>(((second >> 13) & 3) << 26);
    }

    // -------------------------------------------------------------- front end

    static constexpr uint32_t kFirstPll = detail::bit(21), kSecondPll = detail::bit(20);
    static constexpr uint32_t kTransmitPaths = 0x1Fu << 17;

    // The lock is kept for the 30 us between the two: nobody then sees, or
    // changes, half of it. It isn't needed for the time after the second.
    bool plls_on(uint32_t second_us) {
        {
            HeldLock lock(*this, Shared::Plls);
            if (!lock.held) return false;
            put<0x18003008, kFirstPll>(kFirstPll);
            bus_.us(30);
            put<0x18003008, kSecondPll>(kSecondPll);
        }
        bus_.us(second_us);
        return true;
    }
    bool plls_off() {
        HeldLock lock(*this, Shared::Plls);
        if (!lock.held) return false;
        put<0x18003008, kFirstPll | kSecondPll>(0);
        return true;
    }

    // The hardware adjusts itself; there is no result to read.
    bool adjust_front_end() {
        put<0x18003000, 1>(1);
        bus_.us(60);
        put<0x18003000, 1>(0);
        if (!plls_on(60)) return false;
        put<0x18003000, kTransmitPaths>(kTransmitPaths);
        bus_.us(800);
        put<0x18003000, kTransmitPaths>(0);
        return plls_off();
    }

    // -------------------------------------------------------- votes and notes

    bool vote(uint32_t n, bool want) {
        const uint32_t mine = detail::bit(n);
        bool had = false;
        {
            HeldLock lock(*this, Shared::Votes);
            if (!lock.held) return false;
            const uint32_t old = get<0x18052830>();
            const uint32_t votes = want ? old | mine : old & ~mine;
            had = (old & mine) != 0;
            put<0x18052830, detail::kWhole>(votes);
            put<0x18001900, 2>(votes ? 2 : 0);
        }
        if (!want) return true;
        if (poll(5000, 10, [this] { return !(get<0x18005008>() & detail::bit(26)); })) return true;
        // No failure leaves a new vote behind.
        if (!had && !vote(n, false)) owed_votes_ |= mine;
        return false;
    }

    bool note_radios(uint32_t radios) {
        HeldLock lock(*this, Shared::Votes);
        if (!lock.held) return false;
        put<0x18052834, 9>(radios);
        return true;
    }

    bool clear_notes() {
        constexpr uint32_t votes = 0x18052830, radios = 0x18052834;
        for (uint32_t at = kNotesAddress; at < kNotesAddress + kNotesBytes; at += 4)
            if (at != votes && at != radios) store(at, 0);
        // These two change only under their lock, the first time as well.
        HeldLock lock(*this, Shared::Votes);
        if (!lock.held) return false;
        put<votes, detail::kWhole>(0);
        put<radios, detail::kWhole>(0);
        return true;
    }

    // --------------------------------- what depends on the radios that are on

    // Does every step, whatever the one before said. The order isn't known to
    // matter; the note comes last because it tells the firmwares about the rest.
    bool apply(uint32_t radios) {
        const bool bluetooth = radios & radio_bit(Radio::Bluetooth);
        const bool alone = radios == radio_bit(Radio::Bluetooth);
        bool ok = false;

        const bool caller_votes = get<0x18052830>() & detail::bit(kVoteHost) & ~owed_votes_;
        if (vote(kVoteHost, true)) {
            ok = chip_put<0xA18, 0xC180>(alone ? 0x100 : 0xC180);
            ok = chip_put<0xA1C, 0xF0FF0080>(alone ? 0x70FF0000 : 0x50550080) && ok;
            if (!caller_votes && !vote(kVoteHost, false)) {
                owed_votes_ |= detail::bit(kVoteHost);
                ok = false;
            }
        }
        for (const auto &c : detail::kCommands)
            if (c.value != c.bluetooth_only)
                merge(detail::kSleepCommands + c.offset, c.bits, alone ? c.bluetooth_only : c.value);

        const uint32_t with = get<0x18000008>();
        if (((with & detail::bit(7)) != 0) != bluetooth)
            put<0x18000008, 0xFFFF0000 | detail::bit(7)>(0x42540000 | (bluetooth ? detail::bit(7) : 0));
        put<kBusWatchAddress, detail::kWhole>(kBusWatchValue);
        put<0x18001B00, 7>(0);
        return note_radios(radios) && ok;
    }

    // Does what earlier calls had to leave undone while a radio is on.
    bool settle() {
        if (!d_unsure_ && !owed_settings_ && !owed_votes_) return true;
        if (d_unsure_) d_unsure_ = !forbid<detail::kD>();
        const Radio any = has(Radio::Bluetooth) ? Radio::Bluetooth : Radio::Wifi;
        if (!hold(any)) return false;
        for (uint32_t n = kVoteHost; n <= kVoteWifi; ++n)
            if ((owed_votes_ & detail::bit(n)) && vote(n, false)) owed_votes_ &= ~detail::bit(n);
        if (owed_settings_) owed_settings_ = !apply(radios_);
        drop(any);
        return !d_unsure_ && !owed_settings_ && !owed_votes_;
    }

    // ------------------------------------------------------------------- pins

    void pins_to_radio() {
        // The level comes before the direction, so that pin 180 starts high.
        strobe<0x10005154, detail::bit(20)>();
        strobe<0x10005054, detail::bit(20)>();
        // Pin 180 keeps use 0 until the radio chip has looked at it.
        put<0x10005460, 0x0FFFFFFF>(0x01101111);
        put<0x10005450, 0xFFFF0000>(0x11110000);
        put<0x11EA0000, 0x0003FFF8>((1u << 15) | (1u << 9) | (1u << 6) | (1u << 3));
        strobe<0x11EA0058, detail::bit(14) | detail::bit(11)>();
        strobe<0x11EA0074, detail::bit(14) | detail::bit(11)>();
    }
    void pin_180_to_radio() { put<0x10005460, 0x000F0000>(0x00010000); }
    // On every way off, while A and B are still on.
    void pins_at_rest() {
        // Pin 180 becomes a low input before it loses its use: with use 0 it shows
        // at once what stands here, and a high output would feed the radio chip.
        // No reason is known for the order of these two.
        strobe<0x10005158, detail::bit(20)>();
        strobe<0x10005058, detail::bit(20)>();
        put<0x10005450, 0xFFFF0000>(0);
        put<0x10005460, 0x0FFFFFFF>(0);
        strobe<0x11EA0078, detail::bit(14) | detail::bit(11)>();
        strobe<0x11EA0054, detail::bit(14) | detail::bit(11)>();
    }

    // --------------------------------------------------------------- going on

    static constexpr uint32_t kNotInReset = 1, kIsolated = 2, kFirstSwitch = 4, kSecondSwitch = 8,
                              kClockStopped = 16;

    template <uint32_t Mask> void power_word(uint32_t value) { put<0x10006304, Mask>(value); }
    void power_key() { put<0x10006000, 0xFFFF0001>(0x0B160001); }

    bool at(const char *step) {
        step_ = step;
        return true;
    }

    bool supplies_on(Radio r) {
        rest_state_ = Rest::LeftOn; // until power_down() has shown the opposite
        // Neither C nor D may be permitted while a voltage changes.
        return at("taking C and D from the hardware") && forbid<detail::kC>() && forbid<detail::kD>() &&
               at("voltage of B") && correct_voltage<detail::kB>() && at("voltage of C") &&
               correct_voltage<detail::kC>() && at("voltage of D") &&
               (r != Radio::Wifi || correct_voltage<detail::kD>()) && at("supply A") &&
               supply_on<detail::kA>() && at("supply B") && supply_on<detail::kB>();
    }

    bool common_part_on(Radio r) {
        using detail::bit;
        pins_to_radio();
        power_key();
        hold_reset(true);
        at("first power switch");
        power_word<kFirstSwitch>(kFirstSwitch);
        if (!poll(5000, 10, [this] { return (get<0x1000616C>() & 2) != 0; })) return false;
        at("second power switch");
        power_word<kSecondSwitch>(kSecondSwitch);
        if (!poll(5000, 10, [this] { return (get<0x10006170>() & 2) != 0; })) return false;
        // The clock before the isolation, as it has run on the device.
        power_word<kClockStopped>(0);
        bus_.us(1);
        power_word<kIsolated>(0);
        power_word<kNotInReset>(kNotInReset);
        hold_reset(false);
        bus_.us(500);

        at("way for answers");
        put<0x1020E504, 1>(1);
        strobe<0x10001718, bit(1)>();
        if (!poll(50'000, 10, [this] { return !(get<0x10001724>() & bit(2)); })) return false;
        at("way for requests");
        strobe<0x100012A4, bit(13) | bit(14)>();
        if (!poll(50'000, 10, [this] { return !(get<0x10001228>() & bit(13)); })) return false;
        at("power signs");
        if (!works()) return false;
        bus_.ms(6); // for the crystal, counted from the last of the conditions above
        open_ = true;

        at("waking the common part");
        ++holds_[index(r)];
        request(r, true);
        if (!awake()) return false;
        at("number of the subsystem");
        for (int i = 0; i < 10; ++i) {
            if (i) bus_.ms(20);
            if (get<0x18001000>() == detail::kSubsystemNumber) return true;
        }
        return false;
    }

    bool radio_chip_on() {
        at("reset of the radio chip");
        put<0x18001900, 1>(1);
        at("number of the radio chip");
        if (!identify_chip()) return false;
        // It has answered, so it has looked at pin 180. Not before that.
        pin_180_to_radio();
        return at("first values of the radio chip") && chip_put<0x064>(0x7700) && chip_put<0x0BC>(0x21) &&
               chip_put<0x384>(0x2008) && chip_put<0x394>(0x2008) &&
               // The two regulators go off before the front end adjusts itself: it
               // has never run otherwise. The reason isn't known.
               chip_put<0x380>(0x000E8002) && chip_put<0x390>(0x000E8002) && chip_put<0xA18>(0xF6E8FFF5) &&
               chip_put<0xA1C>(0x55555FFF) && at("fuses of the radio chip") && trim_from_fuses();
    }

    bool front_end_on() {
        put_all(detail::kFrontSettings);
        return at("adjustment of the front end") && chip_put<0x070>(0x80000000) && adjust_front_end() &&
               chip_put<0x070>(5);
    }

    // What must not happen before the front end has adjusted itself and is in
    // normal use: the adjustment runs in the state in which it always has. With
    // an earlier permission the hardware could switch C on in the middle of it.
    // The order in here is free, but for the requests for the crystal.
    bool after_adjustment(Radio r) {
        using detail::bit;
        put_all(detail::kLateSettings);
        // The new requests are on before the old one goes off.
        put<0x18001C00, bit(0) | (0x7FFu << 4) | bit(18)>(bit(0) | (0x3FFu << 4) | bit(18));
        put<0x18001834, 7u << 4>(7u << 4); // one for each part, whichever radio is on
        put<0x18001834, 1>(0);
        at("permission for C and D");
        return permit<detail::kC>() && (r != Radio::Wifi || permit<detail::kD>());
    }

    bool settings(Radio r) {
        using detail::bit;
        put_all(detail::kHostSettings);
        put_all(detail::kCommonSettings);
        at("notes");
        if (!clear_notes()) return false;
        put<0x18052820, detail::kWhole>(get<0x18001818>());
        put<0x18052838, detail::kWhole>(3);
        for (const auto &c : detail::kCommands)
            merge(detail::kSleepCommands + c.offset, c.bits, c.value);

        if (!radio_chip_on() || !front_end_on()) return false;
        if (!after_adjustment(r)) return false;
        at("settings for the radios");
        if (!apply(radio_bit(r))) return false;
        // Last of all: from here on the common part may sleep.
        put<0x18001860, 0xF200>((1u << 12) | bit(9));
        put<0x18001860, 1>(1);
        return true;
    }

    bool start(Radio r) {
        if (!state_known()) return false;
        // Whatever another system or a failed attempt has left on goes off first.
        if (rest_state_ != Rest::Off && !power_down(true)) return refuse("something stays on");
        if (!rest()) return refuse("the clock stands still");
        const uint64_t begin = bus_.now_us();
        bool common = false;
        const bool ok = supplies_on(r) && (common = true) && common_part_on(r) && settings(r);
        if (!ok) {
            bus_.log("radio power: start failed at: %s\n", step_);
            power_down(common);
            return false;
        }
        radios_ = radio_bit(r);
        drop(r);
        bus_.log("radio power: common part started in %u us\n", static_cast<unsigned>(since(begin)));
        return true;
    }

    // A second radio. The first one runs on, whatever happens here.
    bool join(Radio r) {
        const bool wifi = r == Radio::Wifi;
        if (!state_known()) return false;
        bool ok = true;
        at("supply D");
        if (wifi) {
            d_unsure_ = !forbid<detail::kD>();
            ok = !d_unsure_ && correct_voltage<detail::kD>();
        }
        ok = ok && at("waking the common part") && hold(r);
        if (ok) {
            ok = at("permission for D") && (!wifi || permit<detail::kD>()) &&
                 at("settings for both radios") && apply(radios_ | radio_bit(r));
            if (ok) {
                radios_ |= radio_bit(r);
                owed_settings_ = false;
            } else {
                if (wifi) d_unsure_ = !forbid<detail::kD>();
                owed_settings_ = !apply(radios_);
            }
            drop(r);
        }
        if (!ok) bus_.log("radio power: start of the second radio failed at: %s\n", step_);
        return ok;
    }

    // -------------------------------------------------------------- going off

    // One of two. C stays, because both need it.
    bool leave(Radio r) {
        const Radio other = r == Radio::Wifi ? Radio::Bluetooth : Radio::Wifi;
        radios_ &= ~radio_bit(r);
        owed_settings_ = true;
        const bool held = hold(other);
        if (r == Radio::Wifi) d_unsure_ = !forbid<detail::kD>();
        if (held) owed_settings_ = !apply(radios_);
        forget_requests(r);
        if (held) drop(other);
        if (owed_settings_) bus_.log("radio power: settings for the remaining radio are not complete\n");
        return !owed_settings_ && !d_unsure_;
    }

    void forget_requests(Radio r) {
        ++epoch_[index(r)]; // an Awake from before gives nothing back any more
        if (holds_[index(r)] > 1) holds_[index(r)] = 1;
        drop(r);
    }

    // Everything off, without any access to 0x18......, whatever the state. Each
    // step is done and each wait has its end. `common` is false if nothing but
    // the supplies was touched.
    bool power_down(bool common) {
        const bool was_off = rest_state_ == Rest::Off;
        open_ = false; // from here on the accessors refuse 0x18......
        chip_known_ = false;
        radios_ = clock_users_ = owed_votes_ = 0;
        holds_[0] = holds_[1] = 0;
        ++epoch_[0];
        ++epoch_[1];
        owed_settings_ = d_unsure_ = false;

        bool clean = forbid<detail::kC>();
        clean = forbid<detail::kD>() && clean;
        if (common) clean = common_part_off() && clean;
        pins_at_rest();
        const bool b = supply_off<detail::kB>();
        const bool a = supply_off<detail::kA>();
        clean = is_off<detail::kB>(b) && clean;
        clean = is_off<detail::kA>(a) && clean;
        if (!was_off || !clean) off_at_ = bus_.now_us();
        rest_state_ = clean ? Rest::Off : Rest::LeftOn;
        bus_.log("radio power: supplies after going off: A %c, B %c, C %c, D %c\n", state_of<detail::kA>(),
                 state_of<detail::kB>(), state_of<detail::kC>(), state_of<detail::kD>());
        return clean;
    }

    bool common_part_off() {
        using detail::bit;
        power_key();
        strobe<0x100012A0, bit(13) | bit(14)>();
        if (!poll(100'000, 10, [this] { return (get<0x10001228>() & bit(13)) != 0; }))
            bus_.log("radio power: the way for requests did not close\n");
        if (!poll(100'000, 10, [this] { return (get<0x10001228>() & bit(14)) != 0; }))
            bus_.log("radio power: bit 14 of the way for requests did not close\n");
        strobe<0x10001714, bit(1)>();
        // This sign usually doesn't come, and the next start is good all the same.
        if (!poll(10'000, 10, [this] { return (get<0x10001724>() & bit(2)) != 0; }))
            bus_.log("radio power: the way for answers did not show that it closed\n");
        power_word<kIsolated>(kIsolated);
        // The reverse of going on.
        hold_reset(true);
        power_word<kNotInReset>(0);
        power_word<kClockStopped>(kClockStopped);
        power_word<kSecondSwitch>(0);
        power_word<kFirstSwitch>(0);
        put<0x1020E504, 1>(0);
        if (poll(5000, 10, [this] { return !((get<0x1000616C>() | get<0x10006170>()) & 2); })) return true;
        bus_.log("radio power: the common part stayed on, a power sign still reads 1\n");
        return false;
    }

    // After the write to switch it off: does the supply say so, too? A 1 that
    // stays means that a request line still asks for it. No answer in three tries
    // counts as "on", as nobody knows.
    template <const Supply &S> bool is_off(bool written) {
        if (!written) return false;
        uint16_t state = 1;
        bool answer = true;
        poll(5000, 100, [&] {
            answer = pmic_get(S.state, state);
            return !answer || !(state & 1);
        });
        if (answer && !(state & 1)) return true;
        bus_.log("radio power: supply %c stayed on, its state %s\n", S.name,
                 answer ? "still reads 1" : "can't be read");
        return false;
    }
    template <const Supply &S> char state_of() {
        uint16_t v = 0;
        if (!bus_.pmic_read(S.state, v)) return '?';
        return (v & 1) ? '1' : '0';
    }

    Bus &bus_;
    const char *step_ = "";
    uint64_t off_at_ = 0;
    uint32_t radios_ = 0;        // bits as in the shared note
    uint32_t holds_[2] = {0, 0}; // wake requests of each radio
    uint32_t epoch_[2] = {0, 0}; // counts how often a radio went off
    uint32_t clock_users_ = 0;
    uint32_t owed_votes_ = 0; // votes that could not be taken back yet
    Rest rest_state_ = Rest::Unknown;
    bool open_ = false;       // 0x18...... may be touched
    bool chip_known_ = false; // the radio chip has the number that our values are for
    bool rest_longer_ = false;
    bool owed_settings_ = false; // the settings don't fit the radios that are on
    bool d_unsure_ = false;      // D may still be permitted without Wi-Fi
};

// Holds a wake request for as long as it lives. Its constructor and destructor
// are calls to Power, so they need the caller's lock as well. If the radio is
// switched off meanwhile, the destructor does nothing.
template <class Bus> class Awake {
  public:
    Awake(Power<Bus> &power, Radio radio)
        : power_(power), radio_(radio), held_(power.wake(radio)),
          epoch_(power.epoch_[Power<Bus>::index(radio)]) {}
    ~Awake() {
        if (held_ && epoch_ == power_.epoch_[Power<Bus>::index(radio_)]) power_.release(radio_);
    }
    Awake(const Awake &) = delete;
    Awake &operator=(const Awake &) = delete;
    explicit operator bool() const { return held_; }

  private:
    Power<Bus> &power_;
    const Radio radio_;
    const bool held_;
    const uint32_t epoch_;
};

} // namespace malum::mt6893_radio_power

#endif

// SPDX-License-Identifier: MIT
//
// A model of the hardware around the radio subsystem, written from the
// fact sheet and without using anything from the header under test. It
// ends the program at the first thing that the sheet forbids. Time is virtual.
#pragma once

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;

inline thread_local const char* g_case = "";

[[noreturn]] __attribute__((format(printf, 1, 2))) inline void broken(const char* f, ...) {
    va_list a;
    va_start(a, f);
    char text[400];
    vsnprintf(text, sizeof text, f, a);
    va_end(a);
    printf("FAIL [%s] %s\n", g_case, text);
    fflush(stdout);
    _Exit(1);
}
#define NEED(c, ...) do { if (!(c)) broken(__VA_ARGS__); } while (0)

enum class Hang { None, Switch1, Switch2, Answers, Requests, Close13, Close14, Asleep, Off1, Off2,
                  Link, Fuse, ChipClock, Number, Count };

class Model {
public:
    static constexpr u64 kForever = ~u64{0};
    static constexpr u64 us_ = 1000;  // time is kept in ns

    // ------------------------------------------------------------ test knobs
    Hang hang = Hang::None;
    u32 number = 0x20010101, chip_number = 0x66358A11;
    bool fuses_valid = true;
    bool answers_sign_comes = false;   // it doesn't, on the device
    bool firmware_locks = false;       // takes locks now and then
    bool firmware_votes = false;       // and votes when it does
    int lose_from = 0, lose_count = 0; // power chip writes, counted from 1
    bool lost_takes_effect = false;    // answered "no", but done
    bool silent_loss = false;          // answered "yes", but not done
    bool reads_dead = false;
    int drifting = -1;                 // supply whose voltage doesn't stay
    int state_stuck = -1;              // supply whose state stays 1
    int state_silent = -1;             // supply whose state gets no answer while it is off,
    int silent_reads = 0;              // for so many reads
    u64 away_at_pause = 0, away_at_clock = 0;
    bool clock_stands = false;
    u64 need_rest_us = 50'000;
    int steal_after[32];               // the firmware keeps lock n for ever after so many of our turns
    bool dead_bus = false;             // the bus closes by itself

    // -------------------------------------------------------------- counters
    u64 t = 5'000'000'000;
    int pmic_writes = 0;
    u64 pauses = 0, clocks = 0, sub_accesses = 0, outside_writes = 0, chip_writes = 0;
    u64 rest_seen_us = 0;
    std::vector<std::string> lines;

    explicit Model(u32 seed = 1) : rng_(seed) {
        for (int& s : steal_after) s = -1;
        for (u32 a : {0x1C2Eu, 0x1C1Cu, 0x1BE2u, 0x1C08u}) pm_[u16(a)] = u16(rnd() & ~3u);
        pm_[0x202E] = u16((rnd() & 0xF0F0) | 0x0400);
        pm_[0x1F98] = u16((rnd() & 0xF0FF) | 0x0D00);
        pm_[0x1F9C] = u16((rnd() & 0xF0FF) | 0x0D00);
        pm_[0x18B4] = u16((rnd() & 0xFF80) | 0x30);
        for (u32 a : {0x10001228u, 0x10001724u, 0x10005450u, 0x10005460u, 0x10006000u, 0x10006304u,
                      0x1000616Cu, 0x10006170u, 0x10006504u, 0x10007018u, 0x1020E504u, 0x11EA0000u})
            o_[a] = rnd();
        o_[0x10001228] |= 3u << 13;
        o_[0x10001724] |= 4;
        o_[0x10005450] &= 0xFFFF;
        o_[0x10005460] &= 0xF0000000;
        o_[0x10006000] &= ~1u;
        o_[0x10006304] = (o_[0x10006304] & ~0x1Fu) | 0x12;
        o_[0x1000616C] &= ~2u;
        o_[0x10006170] &= ~2u;
        o_[0x10006504] |= 1;
        o_[0x10007018] = (o_[0x10007018] & 0xFFFFFF) | 1u << 9;
        o_[0x1020E504] &= ~1u;
        for (u32& f : fuse_) f = rnd() | 0x10101010;
        fuse_[1] |= 0x8080;
        foreign_ = o_;
        foreign_pm_ = pm_;
    }

    // Everything on, as another system leaves it: no key, higher voltages, and
    // the common part may sleep.
    void left_on() {
        pm_[0x1C2E] |= 3; pm_[0x1C1C] |= 3;
        set_volt(1, 0x0505); set_volt(2, 0x0E00); set_volt(3, 0x0E00);
        lines_[0] = lines_[1] = 0xF0; lines_[2] = 0x60; lines_[3] = 0x40;
        way_[0] = way_[1] = way_[2] = way_[3] = 0;
        o_[0x10005450] |= 0x11110000; o_[0x10005460] |= 0x01111111;
        o_[0x10006304] = (o_[0x10006304] & ~0x1Fu) | 0x0D;
        o_[0x1000616C] |= 2; o_[0x10006170] |= 2;
        o_[0x10007018] &= ~(1u << 9);
        o_[0x1020E504] |= 1;
        o_[0x10001228] = (o_[0x10001228] & ~(1u << 13)) | 1u << 14;
        o_[0x10001724] &= ~4u;
        pulls_ = {0, 0x4800};
        leave_pin_180_high();
        inherited_[1] = inherited_[2] = inherited_[3] = true;
        ran_ = true;
        key_ = false;
        t += 1'000'000'000;
        power_up_junk();
        s_[0x18001860] |= 1;
        answers_open_ = requests_open_ = true;
    }
    // Another system may leave it so even with the supplies off.
    void leave_pin_180_high() { pin180_out_ = pin180_high_ = true; }
    void set_volt(int i, u16 code) {
        const u16 m = i == 1 ? 0x0F0F : 0x0F00;
        pm_[kVolt[i]] = u16((pm_[kVolt[i]] & ~m) | code);
    }
    void set_vs2(u16 code) { pm_[0x18B4] = u16((pm_[0x18B4] & 0xFF80) | code); }
    void software_holds(int i) { pm_[kCtrl[i]] |= 1; }
    void set_low_power(int i) { pm_[kCtrl[i]] |= 2; foreign_pm_ = pm_; }
    void supplies_dont_follow() { o_[0x10006504] &= ~1u; }
    void set_fuse_flags(bool first, bool second) {
        fuse_[1] = (fuse_[1] & ~0x8080u) | (first ? 0x80 : 0) | (second ? 0x8000 : 0);
    }
    void firmware_keeps(u32 lock, u64 us) { fw_until_[lock] = us == kForever ? kForever : t + us * us_; }
    void firmware_gives_all() {
        for (u32 n : {11u, 19u, 20u}) { fw_until_[n] = 0; steal_after[n] = -1; }
    }

    // ------------------------------------------------- what the header is given

    u32 rd(u32 a) {
        Guard g(*this);
        tick(100);
        if ((a >> 24) == 0x18) return sub_read(a);
        switch (a) {
        case 0x10001228: {
            u32 v = o_[a] & ~(3u << 13);
            const bool closed = !requests_open_ && t >= requests_at_ && hang != Hang::Close13;
            const bool opened = requests_open_ && t >= requests_at_ && hang != Hang::Requests;
            const bool b13 = dead_bus || (requests_open_ ? !opened : closed);
            return v | (b13 ? 1u << 13 : 0) | (hang == Hang::Close14 ? 0 : 1u << 14);
        }
        case 0x10001724: {
            const bool sign = answers_open_ ? (t < answers_at_ || hang == Hang::Answers)
                                            : (!answers_ran_ || (answers_sign_comes && t >= answers_at_));
            return (o_[a] & ~4u) | (sign ? 4 : 0);
        }
        case 0x1000616C: return (o_[a] & ~2u) | (sign(0) ? 2 : 0);
        case 0x10006170: return (o_[a] & ~2u) | (sign(1) ? 2 : 0);
        case 0x10005050: return 0x5A05A5A5 | (pin180_out_ ? 1u << 20 : 0);
        case 0x10005150: return 0x0A0A5A5A | (pin180_high_ ? 1u << 20 : 0);
        case 0x10005450: case 0x10005460: case 0x10006000: case 0x10006304: case 0x10006504:
        case 0x10007018: case 0x1020E504: case 0x11EA0000:
            return o_[a];
        default: broken("read of %08x, which is not described or can't be read", a);
        }
    }

    void wr(u32 a, u32 v) {
        Guard g(*this);
        tick(100);
        if ((a >> 24) == 0x18) return sub_write(a, v);
        ++outside_writes;
        switch (a) {
        case 0x100012A0:
            NEED(v && !(v & ~0x6000u), "foreign bit in %08x", a);
            requests_open_ = false; requests_at_ = t + 20 * us_; closing_since_ = t;
            return;
        case 0x100012A4:
            NEED(v && !(v & ~0x6000u), "foreign bit in %08x", a);
            NEED(!(rd(0x10001724) & 4) && answers_open_, "requests opened before answers");
            bus_may_open();
            if (v & 0x2000) { requests_open_ = true; requests_at_ = t + 20 * us_; }
            return;
        case 0x10001714: {
            NEED(v == 2, "foreign bit in %08x", a);
            const bool shut = dead_bus || (!requests_open_ && t >= requests_at_ && hang != Hang::Close13);
            NEED(shut || (!requests_open_ && t - closing_since_ >= 100'000 * us_), "answers closed before requests");
            if (answers_open_) answers_ran_ = true;
            answers_open_ = false; answers_at_ = t + 20 * us_; answers_closed_ = t;
            return;
        }
        case 0x10001718:
            NEED(v == 2, "foreign bit in %08x", a);
            bus_may_open();
            answers_open_ = true; answers_at_ = t + 20 * us_;
            return;
        case 0x10005054: case 0x10005154:
            NEED(v == 1u << 20, "foreign bit in %08x", a);
            NEED(supplied(), "pin 180 driven into a chip without supply");
            (a == 0x10005054 ? pin180_out_ : pin180_high_) = true;
            return;
        case 0x10005058: case 0x10005158:
            NEED(v == 1u << 20, "foreign bit in %08x", a);
            (a == 0x10005058 ? pin180_out_ : pin180_high_) = false;
            return;
        case 0x10005450: return pins(a, v, 0xFFFF0000);
        case 0x10005460: return pins(a, v, 0x0FFFFFFF);
        case 0x10006000:
            NEED(!((v ^ o_[a]) & 0xFFFE), "foreign bit in %08x", a);
            NEED((v >> 16) == 0x0B16 && (v & 1), "wrong key in %08x", a);
            key_ = true;
            o_[a] = v & 0xFFFF;
            return;
        case 0x10006304: return power_word(v);
        case 0x10007018: {
            NEED((v >> 24) == 0x88, "reset register without its key");
            NEED(!((v ^ o_[a]) & 0xFFFFFF & ~(1u << 9)), "foreign reset changed");
            const bool now = v >> 9 & 1, was = o_[a] >> 9 & 1;
            if (was && !now) reset_may_end();
            if (!was && now) NEED(o_[0x10006304] & 2, "reset before isolation");
            if (was != now) reset_changed_ = t;
            o_[a] = (o_[a] & ~(1u << 9)) | (v & 1u << 9);
            return;
        }
        case 0x1020E504:
            NEED(!((v ^ o_[a]) & ~1u), "foreign bit in %08x", a);
            if (!(v & 1) && (o_[a] & 1)) NEED(!requests_open_ && !answers_open_, "clock for accesses off before the bus closed");
            if ((v & 1) && !(o_[a] & 1)) clock_on_ = t;
            o_[a] = v;
            return;
        case 0x11EA0000:
            NEED(!((v ^ o_[a]) & ~0x3FFF8u), "foreign bit in %08x", a);
            o_[a] = v;
            return;
        case 0x11EA0054: case 0x11EA0058: case 0x11EA0074: case 0x11EA0078:
            NEED(v && !(v & ~0x4800u), "foreign bit in %08x", a);
            if (a == 0x11EA0054) pulls_.down |= v;
            if (a == 0x11EA0058) pulls_.down &= ~v;
            if (a == 0x11EA0074) { NEED(supplied(), "pull-up into a chip without supply"); pulls_.up |= v; }
            if (a == 0x11EA0078) pulls_.up &= ~v;
            return;
        default: broken("write of %08x to %08x, which is not described or read only", v, a);
        }
    }

    bool pmic_read(u16 reg, u16& value) {
        Guard g(*this);
        tick(10 * us_);
        for (int i = 0; i < 4; ++i) {
            if (reg == kCtrl[i]) return give(value, pm_[reg]);
            if (reg == kState[i] && state_silent == i && !is_on(i) && silent_reads > 0) { --silent_reads; return false; }
            if (reg == kState[i]) return give(value, u16(0xA0 | (is_on(i) || state_stuck == i ? 1 : 0)));
            if (reg == kVolt[i] && i) {
                if (!reads_dead) volt_read_[i] = volt_right(i);
                return give(value, pm_[reg]);
            }
        }
        if (reg == 0x18B4) return give(value, pm_[reg]);
        broken("read of register %04x of the power chip", reg);
    }

    bool pmic_update(u16 expected, u16 reg, u16 mask, u16 value) {
        Guard g(*this);
        tick(10 * us_);
        int i = 0;
        bool control = false;
        for (; i < 4; ++i) {
            if (reg == kCtrl[i]) { control = true; break; }
            if (reg == kVolt[i] && i) break;
        }
        NEED(i < 4, "write to register %04x of the power chip", reg);
        if (control) {
            const bool ok = i < 2 ? (mask == 1 && value <= 1) || (mask == 2 && value == 2) : mask == 2 && value == 0;
            NEED(ok, "control of supply %c: mask %x, value %x", 'A' + i, mask, value);
        } else {
            NEED(mask == (i == 1 ? 0x0F0F : 0x0F00) && value == (i == 1 ? 0x0400 : 0x0D00),
                 "voltage of supply %c: mask %x, value %x", 'A' + i, mask, value);
        }
        if (expected != pm_[reg]) return false;
        const Fate f = next_write();
        if (f == Fate::Lost) return silent_loss;
        const bool was = pm_[reg] & 1;
        const bool on = control && mask == 1 && value == 1;
        if (on && !was) may_switch_on(i);
        if (control && mask == 1 && !value && was) switched_off(i);
        if (!control) {
            NEED(!is_on(i) && !(i > 1 && lines_[i]), "voltage of supply %c changed while it is on or permitted", 'A' + i);
            volt_read_[i] = false;
        }
        pm_[reg] = u16((pm_[reg] & ~mask) | value);
        if (on && !was) { on_at_[i] = t; }
        if (!control && drifting == i) pm_[reg] ^= 0x0100;
        check_supplies();
        return f != Fate::DoneButNo;
    }

    bool pmic_write(u16 reg, u16 value) {
        Guard g(*this);
        tick(10 * us_);
        static constexpr u16 set[] = {0x1C36, 0x1C24, 0x1BEA, 0x1C10}, clear[] = {0, 0, 0x1BEC, 0x1C12},
                             way[] = {0x1C3E, 0x1C2C, 0x1BF2, 0x1C18}, word[] = {0xF0, 0xF0, 0x60, 0x40};
        for (int i = 0; i < 4; ++i) {
            if (reg != set[i] && reg != way[i] && !(clear[i] && reg == clear[i])) continue;
            NEED(value == word[i], "word %04x for register %04x", value, reg);
            const Fate f = next_write();
            if (f == Fate::Lost) return false;
            if (reg == way[i]) way_[i] = 0;
            if (clear[i] && reg == clear[i]) { lines_[i] = 0; volt_read_[i] = false; }
            if (reg == set[i]) {
                if (i > 1 && !lines_[i]) {
                    NEED(volt_read_[i], "supply %c permitted before its voltage was read back", 'A' + i);
                    NEED(!way_[i], "supply %c permitted with its way bits set", 'A' + i);
                    NEED(!(pm_[kCtrl[i]] & 2), "supply %c permitted in low power", 'A' + i);
                    NEED(up(), "supply %c permitted without the common part", 'A' + i);
                    NEED(normal_use_, "supply %c permitted before the adjustment has ended", 'A' + i);
                }
                lines_[i] = value;
            }
            check_supplies();
            return f != Fate::DoneButNo;
        }
        broken("write of %04x to register %04x of the power chip", value, reg);
    }

    void us(u32 n) { pause(u64{n} * us_); }
    void ms(u32 n) { pause(u64{n} * 1000 * us_); }
    u64 now_us() {
        Guard g(*this);
        tick(50);
        const u64 now = clock_stands ? 5'000'000 : t / us_;
        if (++clocks == away_at_clock) t += 100'000 * us_;
        return now;
    }

    __attribute__((format(printf, 2, 3))) void log(const char* f, ...) {
        Guard g(*this);
        char text[400];
        va_list a;
        va_start(a, f);
        vsnprintf(text, sizeof text, f, a);
        va_end(a);
        for (u32 w : fuse_)
            for (const char* form : {"%x", "%X", "%u", "%d"}) {
                char word[20];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
                snprintf(word, sizeof word, form, w);
#pragma clang diagnostic pop
                NEED(!strstr(text, word), "a fuse word in the log");
            }
        lines.push_back(text);
    }

    // ------------------------------------------------------ looking from outside

    void begin() { calls_ops_ = 0; call_began_ = t; lines.clear(); }
    u64 took_us() const { return (t - call_began_) / us_; }
    bool logged(const char* what) const {
        for (const auto& l : lines) if (l.find(what) != std::string::npos) return true;
        return false;
    }
    bool wake_bit(bool wifi) { return s_[wifi ? 0x180601A4 : 0x180601A8] & 1; }
    bool plls_on() { return (s_[0x18003008] >> 20 & 3) == 3; }
    bool plls_off() { return (s_[0x18003008] >> 20 & 3) == 0; }
    u64 second_pll_for_us() const { return (t - pll2_on_) / us_; }
    u32 votes() { return s_[0x18052830]; }
    u32 radios() { return s_[0x18052834]; }
    bool chip_clock() { return s_[0x18001900] & 2; }
    bool permitted(int i) const { return lines_[i] != 0; }
    bool supply(int i) { return is_on(i); }
    u32 transfers() const { return transfers_; }
    bool supply_went_off() const { return off_at_[0] || off_at_[1]; }
    void pin_180_at_rest() {
        NEED(!pin180_out_ && !pin180_high_ && !(o_[0x10005460] >> 16 & 15), "pin 180 isn't at rest");
    }
    void no_lock_held() {
        for (u32 n : {11u, 19u, 20u}) NEED(!ours_[n], "lock %u left behind", n);
    }

    // The values of the sheet for the radios that are on. bt: Bluetooth is on;
    // wifi: Wi-Fi is on.
    void check_settings(bool bt, bool wifi) {
        const bool alone = bt && !wifi;
        struct W { u32 a, m, v; };
        const W want[] = {
            {0x18060124, 1, 0}, {0x18060184, 0xE00, 0xE00}, {0x180601C4, 0xFFFFF, 0x8FB0},
            {0x180601D4, 0xFFFFF, 0x1000}, {0x180601D8, 0xFFFFF, 0x1000}, {0x180601DC, 0xFFFFF, 0x1000},
            {0x18000008, 0x80, bt ? 0x80u : 0u}, {0x18000038, ~0u, 0}, {0x1800003C, ~0u, 0xFF},
            {0x18000050, ~0u, 0}, {0x18000054, ~0u, 1}, {0x18000090, ~0u, 6}, {0x180010F0, 0x1B, 0x1B},
            {0x18001834, 0x71, 0x70}, {0x18001838, 0x8000, 0}, {0x18001840, 0x8000, 0},
            {0x18001848, 0x8000, 0}, {0x18001850, 0x8000, 0}, {0x1800183C, ~0u, 0x02080706},
            {0x18001844, ~0u, 0x02080706}, {0x1800184C, ~0u, 0x02080706}, {0x18001854, ~0u, 0x02080706},
            {0x18001900, 1, 1}, {0x18001A00, 0x10800000, 0x10000000}, {0x18001B00, 7, 0},
            {0x18001C00, 0x47FF1, 0x43FF1}, {0x18002004, 0x30000, 0x30000}, {0x18002018, ~0u, 0x50305A00},
            {0x1800400C, 0x80FF, 0}, {0x1800F000, ~0u, 0x32C8001C},
            {0x18003000, 0x3E0001, 0}, {0x18003004, 0xCF, 0x4F}, {0x180030F4, 0x7FFF7FFF, 0x03140521},
            {0x18003010, ~0u, 0}, {0x18003018, ~0u, 0x144B0160}, {0x18003040, ~0u, 0x10990C13},
            {0x18003058, ~0u, 0xCD258051}, {0x18003078, ~0u, 0xC5258251}, {0x18003094, ~0u, 0xC5258251},
            {0x18003100, ~0u, 0x10990C13},
            {0x18005004, 0x1F, 8}, {0x18005010, 0xFFFF, 0xA03C}, {0x18005014, 0xFFFF, 0xA03C},
            {0x18005018, 0xFFFF, 0xAA18}, {0x1800501C, 0xFFFF, 0xAA18}, {0x18005020, 0xFFFF, 0xA0C8},
            {0x18005024, 0xFFFF, 0xAA00}, {0x18005028, 0xFFFF, 0xA0B4}, {0x1800502C, 0xFFFF, 0xA34C},
            {0x18005030, ~0u, 0}, {0x18005034, ~0u, 0},
            {0x18005038, ~0u, alone ? 0x74E03F75u : 0x74E0FFF5u}, {0x1800503C, ~0u, alone ? 0x76E83F75u : 0x76E8FFF5u},
            {0x18005040, ~0u, 0}, {0x18005044, ~0u, ~0u}, {0x18005048, ~0u, 0x19}, {0x1800504C, ~0u, 0x10400},
            {0x18005050, ~0u, 0x57400000}, {0x18005054, ~0u, 0x57400000},
            {0x18005058, ~0u, alone ? 0x44E03F75u : 0x44E0FFF5u}, {0x1800505C, ~0u, alone ? 0x44E03F75u : 0x44E0FFF5u},
            {0x18005060, ~0u, 1}, {0x18005064, ~0u, 0}, {0x18005068, ~0u, 0x00040019},
            {0x1800506C, ~0u, 0x00410440}, {0x18005070, ~0u, 0x0AF40A04}, {0x18005074, ~0u, 0x00A00090},
            {0x18005078, ~0u, 0x009C008C}, {0x1800507C, 0xFFF, 0xA08}, {0x18005080, 0xFFF, 0x094},
            {0x18005084, 0xFFF, 0x02C}, {0x18005088, ~0u, 0x0AFC0A0C}, {0x1800508C, 0xFFF, 0x0F0},
            {0x18005090, 0xFFF, 0x0F4}, {0x18005094, 0xFFF, 0x0FC}, {0x18005098, 0xFFF, 0x0F8},
            {0x18052800, ~0u, 0x66358A11}, {0x18052820, ~0u, s_[0x18001818]}, {0x18052838, ~0u, 3},
            {0x18052834, ~0u, (bt ? 1u : 0u) | (wifi ? 8u : 0u)}, {0x18052830, 1u << 4, 0},
        };
        for (const W& w : want)
            NEED((s_[w.a] & w.m) == w.v, "%08x is %08x, wanted %08x in %08x", w.a, s_[w.a], w.v, w.m);
        for (u32 i = 0; i < 4; ++i)
            NEED(s_[0x18052804 + 4 * i] == (fuses_valid ? fuse_[i] : 0), "note of fuse word %u", i);
        const W chip[] = {
            {0x064, ~0u, 0x7700}, {0x070, ~0u, 5}, {0x0BC, ~0u, 0x21}, {0x380, ~0u, 0xE8002}, {0x390, ~0u, 0xE8002},
            {0x384, ~0u, 0x2008}, {0x394, ~0u, 0x2008},
            {0xA18, ~0u, alone ? (0xF6E8FFF5 & ~0xC180u) | 0x100 : (0xF6E8FFF5 & ~0xC180u) | 0xC180},
            {0xA1C, ~0u, alone ? (0x55555FFF & ~0xF0FF0080u) | 0x70FF0000 : (0x55555FFF & ~0xF0FF0080u) | 0x50550080},
        };
        for (const W& w : chip)
            NEED((c_[w.a] & w.m) == w.v, "radio chip %03x is %08x, wanted %08x", w.a, c_[w.a], w.v);
        const u32 w = fuse_[1];
        const bool t1 = fuses_valid && (w & 0x80), t2 = fuses_valid && (w & 0x8000);
        u32 want34 = chip0_[0x034], want38 = chip0_[0x038];
        if (t1) { want34 = (want34 & ~0xF000u) | (w >> 3 & 15) << 12; want38 = (want38 & ~(7u << 23)) | (w & 7) << 23; }
        if (t2) want38 = (want38 & ~(3u << 26)) | (w >> 13 & 3) << 26;
        NEED(c_[0x034] == want34 && c_[0x038] == want38, "trim of the thermometer");
        NEED(adjusted_, "front end not adjusted");
        NEED((o_[0x10005450] >> 16) == 0x1111 && (o_[0x10005460] & 0x0FFFFFFF) == 0x01111111, "use of the pins");
        NEED(pulls_.down == 0 && pulls_.up == 0x4800, "pulls");
        NEED((o_[0x11EA0000] & 0x3FFF8) == 0x8248, "driver strength");
    }

    void check_on(bool bt, bool wifi) {
        Guard g(*this);
        no_lock_held();
        NEED(is_on(0) && is_on(1) && lines_[2] && (lines_[3] != 0) == wifi, "supplies for the radios");
        NEED(up(), "common part");
        check_settings(bt, wifi);
        NEED((s_[0x18001860] & 0xF201) == 0x1201, "sleep of the common part");
        check_foreign();
    }

    void check_off() {
        Guard g(*this);
        no_lock_held();
        for (int i = 0; i < 4; ++i) NEED(!is_on(i) && (i < 2 || !lines_[i]), "supply %c is left on", 'A' + i);
        NEED((o_[0x10006304] & 0x1F) == 0x12, "power word %08x", o_[0x10006304]);
        NEED(o_[0x10007018] >> 9 & 1, "not in reset");
        NEED(!requests_open_ && !answers_open_ && !(o_[0x1020E504] & 1), "bus not closed");
        NEED(!(o_[0x10005450] >> 16) && !(o_[0x10005460] & 0x0FFFFFFF), "pins in use");
        NEED(pulls_.up == 0 && pulls_.down == 0x4800, "pulls not at rest");
        pin_180_at_rest();
        check_foreign();
    }
    void check_foreign() {
        const std::map<u32, u32> ours = {{0x10005450, 0xFFFF0000}, {0x10005460, 0x0FFFFFFF}, {0x10006000, 0xFFFF0001},
            {0x10006304, 0x1F}, {0x10007018, 0xFF000200}, {0x1020E504, 1}, {0x11EA0000, 0x3FFF8},
            {0x10001228, ~0u}, {0x10001724, ~0u}, {0x1000616C, ~0u}, {0x10006170, ~0u}, {0x10006504, 1}};
        for (auto [a, v] : foreign_) NEED(!((v ^ o_[a]) & ~ours.at(a)), "foreign bits of %08x", a);
        for (int i = 0; i < 4; ++i) {
            NEED(!((foreign_pm_[kCtrl[i]] ^ pm_[kCtrl[i]]) & ~3), "foreign bits of control %c", 'A' + i);
            if (i) NEED(!((foreign_pm_[kVolt[i]] ^ pm_[kVolt[i]]) & (i == 1 ? 0xF0F0 : 0xF0FF)), "foreign bits of voltage %c", 'A' + i);
        }
    }

    // Threads: every operation is one step. Off unless a test uses threads.
    bool threaded = false;

    // One step of a firmware next to us, for a thread of its own.
    void firmware_step(u32 lock) {
        Guard g(*this);
        if (!up() || !id_seen_ || ours_[lock] || t < fw_until_[lock]) return;
        fw_until_[lock] = t + 100 * us_;
        if (lock == 19) firmware_vote();
    }

private:
    struct Guard {
        Model& m;
        explicit Guard(Model& x) : m(x) { if (m.threaded) m.lock_.lock(); }
        ~Guard() { if (m.threaded) m.lock_.unlock(); }
    };
    enum class Fate { Done, Lost, DoneButNo };
    struct Pulls { u32 up = 0, down = 0x4800; };

    static constexpr u16 kCtrl[] = {0x1C2E, 0x1C1C, 0x1BE2, 0x1C08}, kState[] = {0x1C32, 0x1C20, 0x1BE6, 0x1C0C},
                         kVolt[] = {0, 0x202E, 0x1F98, 0x1F9C};

    u32 rnd() { return rng_(); }

    void tick(u64 ns) {
        t += ns;
        NEED(++calls_ops_ < 3'000'000, "endless waiting");
    }
    void pause(u64 ns) {
        {
            Guard g(*this);
            tick(ns);
            if (++pauses == away_at_pause) t += 100'000 * us_;
        }
        if (threaded) std::this_thread::yield();
    }

    // ------------------------------------------------------------- power chip

    bool give(u16& out, u16 v) {
        if (reads_dead) return false;
        out = v;
        return true;
    }
    Fate next_write() {
        ++pmic_writes;
        if (lose_from && pmic_writes >= lose_from && pmic_writes < lose_from + lose_count)
            return lost_takes_effect ? Fate::DoneButNo : Fate::Lost;
        return Fate::Done;
    }
    bool volt_right(int i) {
        return i == 0 || (pm_[kVolt[i]] & (i == 1 ? 0x0F0F : 0x0F00)) == (i == 1 ? 0x0400 : 0x0D00);
    }
    // C and D: the common part asks for them while it runs.
    bool is_on(int i) { return (pm_[kCtrl[i]] & 1) || (i > 1 && lines_[i] && up()) || (i > 1 && way_[i]); }
    bool supplied() { return (pm_[0x1C2E] & 1) && (pm_[0x1C1C] & 1); }
    void may_switch_on(int i) {
        NEED(i < 2, "supply %c switched by software", 'A' + i);
        NEED(i == 0 || volt_read_[i], "supply %c on before its voltage was read back", 'A' + i);
        NEED(lines_[i] == 0xF0 && !way_[i] && (pm_[kCtrl[i]] & 2), "supply %c on before its request lines and low power", 'A' + i);
        if (i == 1) NEED(is_on(0) && t - on_at_[0] >= 240 * us_, "B on before A has settled");
        // A comes first, so its pause counts from the last of the two that went off.
        const u64 off = i == 0 ? std::max(off_at_[0], off_at_[1]) : off_at_[1];
        NEED(!off || t - off >= need_rest_us * us_, "supply %c on after a pause of only %llu us", 'A' + i,
             (unsigned long long)((t - off) / us_));
        if (i == 0) rest_seen_us = off ? (t - off) / us_ : 0;
    }
    void switched_off(int i) {
        NEED(!(o_[0x10005450] >> 16) && !(o_[0x10005460] & 0x0FFFFFFF) && !pulls_.up && pulls_.down == 0x4800,
             "supply %c off before the pins are at rest", 'A' + i);
        pin_180_at_rest();
        NEED(!(o_[0x10006304] & 0xC), "supply %c off before the common part", 'A' + i);
        off_at_[i] = t;
        volt_read_[i] = false;
    }
    void check_supplies() {
        for (int i = 1; i < 4; ++i) {
            const bool live = is_on(i) || (i > 1 && lines_[i]);
            if (!live) inherited_[i] = false;
            else if (!inherited_[i]) NEED(volt_right(i), "supply %c above its voltage", 'A' + i);
        }
    }
    bool inherited_[4] = {};  // on, and possibly too high, since another system

    // ----------------------------------------------------------- outside, power

    void pins(u32 a, u32 v, u32 mine) {
        NEED(!((v ^ o_[a]) & ~mine), "foreign bit in %08x", a);
        for (u32 n = 0; n < 8; ++n)
            if (mine >> 4 * n & 15) NEED((v >> 4 * n & 15) <= 1, "unknown use of a pin");
        if (v & mine) NEED(supplied(), "pins in use without supply");
        if (a == 0x10005460) {
            const bool was = o_[a] >> 16 & 15, now = v >> 16 & 15;
            if (was && !now) NEED(!pin180_out_ && !pin180_high_, "pin 180 loses its use as a high output");
            if (!was && now) NEED(chip_seen_, "pin 180 in use before the radio chip has answered");
        }
        o_[a] = v;
    }
    bool sign(int i) {
        if (hang == (i ? Hang::Switch2 : Hang::Switch1)) return false;
        const bool closed = o_[0x10006304] >> (2 + i) & 1;
        if (!closed && (hang == (i ? Hang::Off2 : Hang::Off1)) && ran_) return true;
        return closed ? t >= switch_at_[i] + 30 * us_ : t < switch_at_[i] + 30 * us_ && ran_;
    }
    void power_word(u32 v) {
        u32& w = o_[0x10006304];
        NEED(key_, "power word written without its key");
        NEED(!((v ^ w) & ~0x1Fu), "foreign bit in the power word");
        const u32 up_ = v & ~w, down = w & ~v;
        if (up_ & 4) {
            NEED(supplied() && t - on_at_[0] >= 240 * us_ && t - on_at_[1] >= 240 * us_, "first switch before the supplies have settled");
            NEED((w & 0x13) == 0x12, "first switch without isolation or reset");
        }
        if (up_ & 8) NEED((w & 4) && sign(0), "second switch before the first has closed");
        if (down & 2) NEED(sign(0) && sign(1), "isolation ends before both switches have closed");
        if (up_ & 1) reset_may_end();
        if (up_ & 2) {
            NEED(!requests_open_ && !answers_open_, "isolation before the bus is closed");
            const bool shown = answers_sign_comes && t >= answers_at_;
            NEED(shown || t - answers_closed_ >= 10'000 * us_ || !ran_ || !answers_ran_, "didn't wait for the way for answers");
        }
        if (down & 1) NEED(w & 2, "reset before isolation");
        if (up_ & 16) NEED(w & 2, "clock stopped before isolation");
        if (down & 0xC) {
            NEED(w & 2, "switch opened before isolation");
            NEED(!lines_[2] && !lines_[3] || lose_from, "C or D still permitted when the common part goes off");
        }
        if ((v ^ w) & 4) switch_at_[0] = t;
        if ((v ^ w) & 8) switch_at_[1] = t;
        if (down & 16) clock_ran_ = t;
        if ((v ^ w) & 1) reset_changed_ = t;
        if (up_ & 4) { power_up_junk(); ran_ = true; }
        if (down & 0xC) chip_seen_ = id_seen_ = sleep_seen_awake_ = false;
        w = v;
    }
    void reset_may_end() {
        NEED(!(o_[0x10006304] & 0x12), "reset ends while isolated or without clock");
        NEED(sign(0) && sign(1), "reset ends without power");
        NEED(t - clock_ran_ >= us_, "reset ends before the clock has run");
    }
    void bus_may_open() {
        NEED((o_[0x10006304] & 0x1F) == 0x0D && !(o_[0x10007018] >> 9 & 1), "bus opened to a part that is off");
        NEED(t - reset_changed_ >= 500 * us_, "bus opened too early after the reset");
    }
    bool up() { return (o_[0x10006304] & 0x1F) == 0x0D && sign(0) && sign(1) && !(o_[0x10007018] >> 9 & 1); }

    // -------------------------------------------------------------- subsystem

    void power_up_junk() {
        static constexpr u32 known[] = {
            0x18060124, 0x18060184, 0x180601A4, 0x180601A8, 0x180601C4, 0x180601D4, 0x180601D8, 0x180601DC,
            0x18000008, 0x18000038, 0x1800003C, 0x18000050, 0x18000054, 0x18000090, 0x180010F0, 0x18001818,
            0x18001834, 0x18001838, 0x18001840, 0x18001848, 0x18001850, 0x1800183C, 0x18001844, 0x1800184C,
            0x18001854, 0x18001860, 0x18001900, 0x18001A00, 0x18001B00, 0x18001C00, 0x18002004, 0x18002018,
            0x1800400C, 0x1800F000, 0x18003000, 0x18003004, 0x18003008, 0x180030F4, 0x18003010, 0x18003018,
            0x18003040, 0x18003058, 0x18003078, 0x18003094, 0x18003100, 0x18004050, 0x18004054};
        s_.clear();
        for (u32 a : known) s_[a] = rnd();
        for (u32 a = 0x18005004; a <= 0x18005098; a += 4) if (a != 0x18005008 && a != 0x1800500C) s_[a] = rnd();
        for (u32 a = 0; a < 0x4000; a += 4) s_[0x18050000 + a] = rnd() | 1;
        s_[0x180601A4] &= ~1u; s_[0x180601A8] &= ~1u;
        s_[0x18060184] &= ~0x20u;  // a sign, made when it is read
        s_[0x18001860] &= ~1u;
        s_[0x18001834] = (s_[0x18001834] & ~0x70u) | 1;
        s_[0x18001C00] &= ~1u;
        s_[0x18001900] &= ~3u;
        s_[0x18003000] &= ~0x3E0001u;
        s_[0x18003008] &= ~(3u << 20);
        c_.clear();
        for (u32 r : {0x034u, 0x038u, 0x064u, 0x070u, 0x0BCu, 0x108u, 0x380u, 0x384u, 0x390u, 0x394u, 0xA18u, 0xA1Cu}) c_[r] = rnd();
        c_[0x108] &= ~(3u << 29);
        chip0_ = c_;
        for (u32 n = 0; n < 32; ++n) ours_[n] = false;
        noted_votes_ = normal_use_ = false;
        id_seen_ = sleep_seen_awake_ = noted_ = chip_seen_ = rc_done_ = adjusted_ = first18_ = first1c_ = fused_ = clock_seen_ = false;
        looks_ = transfers_ = 0;
        link_until_ = fuse_until_ = wake_at_ = 0;
    }

    bool wake_asked() { return (s_[0x180601A4] | s_[0x180601A8]) & 1; }
    bool sleeps() {
        if (hang == Hang::Asleep) return true;
        return ((s_[0x18001860] & 1) && !wake_asked()) || t < wake_at_;
    }

    void reach(u32 a, bool write) {
        ++sub_accesses;
        NEED(up(), "access to %08x while the subsystem is off: the machine hangs", a);
        NEED(!dead_bus && answers_open_ && t >= answers_at_ && requests_open_ && t >= requests_at_ && (o_[0x1020E504] & 1) &&
                 hang != Hang::Answers && hang != Hang::Requests, "access to %08x with a closed bus: the machine hangs", a);
        NEED(t - std::max({answers_at_, requests_at_, clock_on_}) >= 6'000 * us_, "access to %08x before the crystal is ready", a);
        const bool request = a == 0x180601A4 || a == 0x180601A8;
        if ((a >> 12) != 0x18060) {
            NEED(!(s_[0x18001860] & 1) || wake_asked(), "access to %08x without a wake request", a);
            NEED(sleep_seen_awake_ && !sleeps(), "access to %08x, which may sleep", a);
        }
        if (!request && a != 0x18060184 && a != 0x18001000) NEED(id_seen_, "access to %08x before the subsystem's number was checked", a);
        if (write && !request) NEED(id_seen_, "write to %08x before the subsystem's number was checked", a);
    }

    u32 sub_read(u32 a) {
        reach(a, false);
        if (a >= 0x18072000 && a < 0x18072080) return take_lock((a - 0x18072000) / 4);
        switch (a) {
        case 0x18060184:
            if (!sleeps()) sleep_seen_awake_ = true;
            return (s_[a] & ~0x20u) | (sleeps() ? 0x20 : 0);
        case 0x18001000: {
            const u32 v = hang == Hang::Number || ++looks_ < 3 ? 0xDEAD0000 : number;
            if (v == 0x20010101) id_seen_ = true;
            return v;
        }
        case 0x18004000: return t < link_until_ || link_hangs() ? 0xA20 : 0xA00;
        case 0x18004058:
            NEED(ours_[11], "serial link read without its lock");
            NEED(t >= link_until_ && !link_hangs(), "serial link read while busy");
            return link_value_;
        case 0x18005008: {
            const bool ready = (s_[0x18001900] & 2) && t >= clock_at_ && hang != Hang::ChipClock;
            if (ready) clock_seen_ = true;
            return ready ? 0x5 : 0x5 | 1u << 26;
        }
        default: break;
        }
        const auto it = s_.find(a);
        NEED(it != s_.end(), "read of %08x, which is not described", a);
        if (a == 0x18052830 || a == 0x18052834 || a == 0x18003008) read_under_[a] = turn_;
        return it->second;
    }

    static u32 mine(u32 a) {
        switch (a) {
        case 0x18060124: case 0x180601A4: case 0x180601A8: return 1;
        case 0x18060184: return 0xE00;
        case 0x180601C4: case 0x180601D4: case 0x180601D8: case 0x180601DC: return 0xFFFFF;
        case 0x18000008: return 0xFFFF0080;
        case 0x180010F0: return 0x1B;
        case 0x18001834: return 0x71;
        case 0x18001838: case 0x18001840: case 0x18001848: case 0x18001850: return 0x8000;
        case 0x18001860: return 0xF201;
        case 0x18001900: return 3;
        case 0x18001A00: return 0x10800000;
        case 0x18001B00: return 7;
        case 0x18001C00: return 0x47FF1;
        case 0x18002004: return 0x30000;
        case 0x1800400C: return 0x80FF;
        case 0x18003000: return 0x3E0001;
        case 0x18003004: return 0xCF;
        case 0x18003008: return 0x300000;
        case 0x180030F4: return 0x7FFF7FFF;
        case 0x18005004: return 0x1F;
        case 0x18001818: return 0;
        default: break;
        }
        if (a >= 0x18005010 && a <= 0x1800502C) return 0xFFFF;
        for (u32 o : {0x7Cu, 0x80u, 0x84u, 0x8Cu, 0x90u, 0x94u, 0x98u}) if (a == 0x18005000 + o) return 0xFFF;
        return ~0u;
    }

    void sub_write(u32 a, u32 v) {
        reach(a, true);
        if (a >= 0x18072200 && a < 0x18072280) {
            const u32 n = (a - 0x18072200) / 4;
            NEED(v == 1 && ours_[n], "lock %u given back, but it isn't ours", n);
            ours_[n] = false;
            if (!away_at_pause && !away_at_clock && hang == Hang::None)
                NEED(t - lock_since_[n] <= 1000 * us_, "lock %u kept for too long", n);
            if (n == 19 && noted_votes_) NEED(((s_[0x18001900] & 2) != 0) == (s_[0x18052830] != 0), "the chip's clock doesn't follow the votes");
            return;
        }
        const auto it = s_.find(a);
        NEED(it != s_.end(), "write to %08x, which is not described", a);
        const u32 old = it->second;
        NEED(!((old ^ v) & ~mine(a)), "foreign bit in %08x: %08x to %08x", a, old, v);
        const u32 rise = v & ~old, fall = old & ~v;
        const bool note = a >= 0x18050000 && a < 0x18054000;
        if (note) {
            NEED(v == 0 || a >= 0x18052800, "note in an unknown place, %08x", a);
            if (v && !noted_) {
                for (u32 n = 0x18050000; n < 0x18054000; n += 4) NEED(!s_[n], "a note before the memory is cleared (%08x)", n);
                noted_ = true;
            }
        }
        // Section 9: the adjustment runs in the state in which it always has.
        if (a == 0x18003004 || a == 0x180030F4 || (a >= 0x18001834 && a <= 0x18001854) || a == 0x18001C00 || a == 0x18001A00)
            NEED(normal_use_, "%08x written before the adjustment has ended", a);
        switch (a) {
        case 0x18052830: case 0x18052834:
            NEED(ours_[19], "%08x changed without lock 19", a);
            if (noted_) NEED(read_under_[a] == turn_, "%08x was read before the lock was taken", a);
            if (a == 0x18052830) noted_votes_ = true;
            NEED(!noted_ || !(v & ~(a == 0x18052830 ? 0x70u : 9u)), "unknown bit in %08x", a);
            break;
        case 0x18000008:
            NEED((v >> 16) == 0x4254, "18000008 without its key");
            NEED((v ^ old) & 0x80, "18000008 written although bit 7 is right");
            v = (v & 0xFFFF) | (rnd() & 0xFFFF0000);
            break;
        case 0x18001834:
            if (fall & 1) NEED((old & 0x70) == 0x70 && (s_[0x18001C00] & 1), "nobody asks for the crystal");
            break;
        case 0x180601A4: case 0x180601A8: {
            const bool before = (s_[0x18001860] & 1) && !wake_asked();
            it->second = v;
            if (before && wake_asked()) wake_at_ = t + 100 * us_;
            if ((s_[0x18001860] & 1) && !wake_asked()) sleep_seen_awake_ = false;
            return;
        }
        case 0x18001860:
            if (rise & 1) {
                NEED(wake_asked(), "sleep allowed without a wake request");
                NEED((v & 0xF200) == 0x1200, "sleep allowed before its guards are set");
                check_settings(s_[0x18052834] & 1, s_[0x18052834] & 8);
            }
            break;
        case 0x18001900:
            NEED(!(fall & 1), "radio chip put into reset");
            if (rise & 1) {
                NEED(supplied() && pin180_out_ && pin180_high_ && !(o_[0x10005460] >> 16 & 15), "pin 180 isn't set when the radio chip's reset ends");
                NEED(pulls_.up == 0x4800, "data lines aren't ready");
            }
            if ((v ^ old) & 2) NEED(ours_[19], "the chip's clock changed without lock 19");
            if (rise & 2) { clock_at_ = t + 50 * us_; clock_seen_ = false; }
            break;
        case 0x18003000: {
            const u32 paths = 0x3E0000;
            if (rise) {
                for (auto [r, w] : std::map<u32, u32>{{0x10, 0}, {0x18, 0x144B0160}, {0x40, 0x10990C13}, {0x58, 0xCD258051},
                                                      {0x78, 0xC5258251}, {0x94, 0xC5258251}, {0x100, 0x10990C13}})
                    NEED(s_[0x18003000 + r] == w, "adjustment before setting %03x is in", r);
                NEED(c_[0x380] == 0xE8002 && c_[0x390] == 0xE8002, "adjustment before the two regulators are off");
                NEED(c_[0x070] == 0x80000000, "adjustment before the lines to the front end are cut off");
            }
            if (rise & 1) rc_since_ = t;
            if (fall & 1) { NEED(t - rc_since_ >= 60 * us_, "resistors measured too briefly"); rc_done_ = true; }
            if (rise & paths) {
                NEED(rc_done_ && !(old & 1), "transmit paths before the resistors");
                NEED(plls_on() && t - pll2_on_ >= 60 * us_, "transmit paths before the PLLs are steady");
            }
            if ((v & paths) == paths && (old & paths) != paths) paths_since_ = t;
            if (fall & paths) {
                if ((old & paths) == paths) {
                    NEED(t - paths_since_ >= 800 * us_, "transmit paths adjusted too briefly");
                    adjusted_ = true;
                }
                NEED(adjusted_, "transmit paths were never on together");
            }
            break;
        }
        case 0x18003008:
            NEED(ours_[20], "PLLs changed without lock 20");
            NEED(read_under_[a] == turn_, "18003008 was read before the lock was taken");
            if (rise & 1u << 21) pll1_on_ = t;
            if (rise & 1u << 20) {
                NEED((old & 1u << 21) && t - pll1_on_ >= 30 * us_, "second PLL without a steady first");
                pll2_on_ = t;
            }
            break;
        case 0x18004050:
            NEED(ours_[11], "serial link used without its lock");
            NEED(t >= link_until_ && !link_hangs(), "serial link used while busy");
            NEED((v & ~0xFFFu) == 0xB000 || (v & ~0xFFFu) == 0xA000, "unknown command on the serial link");
            break;
        case 0x18004054:
            NEED(ours_[11], "serial link used without its lock");
            NEED(t >= link_until_ && !link_hangs(), "serial link used while busy");
            it->second = v;
            transfer(s_[0x18004050], v);
            return;
        default: break;
        }
        it->second = v;
    }

    u32 take_lock(u32 n) {
        NEED(n == 11 || n == 19 || n == 20, "lock %u", n);
        NEED(!ours_[n], "lock %u taken twice", n);
        if (t < fw_until_[n]) return 0xFFFFFFFE & rnd();
        if (firmware_locks && fw_turn_[n] != turn_ && rnd() % 4 == 0) {
            fw_turn_[n] = turn_;  // not twice in a row
            fw_until_[n] = t + (rnd() % 300) * us_;
            if (n == 19) firmware_vote();
            return 0;
        }
        if (steal_after[n] == 0) { fw_until_[n] = kForever; return 0; }
        if (steal_after[n] > 0) --steal_after[n];
        ours_[n] = true;
        lock_since_[n] = t;
        ++turn_;
        return 1 | (rnd() & ~1u);
    }
    void firmware_vote() {
        if (!firmware_votes || !noted_) return;
        u32& v = s_[0x18052830];
        v ^= (rnd() & 3) << 5;
        const bool was = s_[0x18001900] & 2;
        s_[0x18001900] = (s_[0x18001900] & ~2u) | (v ? 2 : 0);
        if (v && !was) { clock_at_ = t + 50 * us_; clock_seen_ = false; }
    }

    // ------------------------------------------------------------- radio chip

    bool link_hangs() const { return hang == Hang::Link && transfers_ >= link_hangs_after; }

    void transfer(u32 command, u32 value) {
        const u32 reg = command & 0xFFF;
        const bool write = (command & 0xF000) == 0xA000;
        ++transfers_;
        link_until_ = t + 3 * us_;
        NEED(s_[0x18001900] & 1, "transfer to a radio chip in reset");
        if (!write) {
            NEED(value == 0, "a value with a read");
            if (reg == 0x02C) {
                chip_seen_ = chip_number == 0x66358A11;
                link_value_ = chip_number;
            } else if (reg == 0x108) {
                const bool busy = t < fuse_until_ || hang == Hang::Fuse;
                if (!busy && (c_[reg] >> 30 & 1)) {
                    c_[reg] = (c_[reg] & ~(3u << 29)) | (fuses_valid ? 1u << 29 : 0);
                    fused_ = true;
                }
                link_value_ = c_[reg];
            } else if (reg >= 0x130 && reg <= 0x13C) {
                NEED(fused_ && fuses_valid, "fuse words read before they are valid");
                link_value_ = fuse_[(reg - 0x130) / 4];
            } else {
                NEED(c_.count(reg), "radio chip: read of %03x", reg);
                link_value_ = c_[reg];
            }
            return;
        }
        ++chip_writes;
        NEED(chip_seen_, "radio chip written before its number was checked");
        NEED(c_.count(reg), "radio chip: write to %03x", reg);
        const u32 old = c_[reg];
        u32 m = ~0u;
        if (reg == 0x034) m = 0xF000;
        if (reg == 0x038) m = 0x0F800000;
        if (reg == 0x108) m = 0x63FF00C0;
        NEED(!((old ^ value) & ~m), "radio chip: foreign bit in %03x", reg);
        if (reg == 0x108) {
            NEED((value >> 30 & 1) && !(value & 0x03FF00C0), "fuses: wrong address or mode");
            fuse_until_ = t + 100 * us_;
        }
        if (reg == 0x034 || reg == 0x038) NEED(fused_, "trimmed without fuses");
        if (reg == 0x070) {
            NEED(value == 0x80000000 || value == 5, "070 is %08x", value);
            normal_use_ = value == 5;
            if (value == 5) NEED(adjusted_ && plls_off() && !(s_[0x18003000] & 0x3E0001), "normal use before the adjustment has ended");
        }
        if (reg == 0xA18 || reg == 0xA1C) {
            bool& first = reg == 0xA18 ? first18_ : first1c_;
            if (!first) {
                NEED(value == (reg == 0xA18 ? 0xF6E8FFF5 : 0x55555FFF), "first value of %03x", reg);
                first = true;
            } else {
                NEED((s_[0x18052830] & 1u << 4) && (s_[0x18001900] & 2) && clock_seen_, "%03x without the chip's clock", reg);
                const u32 bits = reg == 0xA18 ? 0xC180 : 0xF0FF0080;
                NEED(!((value ^ old) & ~bits), "radio chip: other bits of %03x", reg);
            }
        }
        c_[reg] = value;
    }

public:
    u32 link_hangs_after = 0;

private:
    std::mt19937 rng_;
    std::recursive_mutex lock_;
    std::unordered_map<u16, u16> pm_, foreign_pm_;
    std::map<u32, u32> o_, foreign_;
    std::unordered_map<u32, u32> s_;
    std::map<u32, u32> c_, chip0_;
    std::map<u32, u64> read_under_;
    u16 lines_[4] = {0, 0, 0, 0};
    u16 way_[4] = {1, 1, 0, 0};
    bool volt_read_[4] = {};
    u64 on_at_[4] = {}, off_at_[4] = {};
    bool key_ = false, ran_ = false;
    bool requests_open_ = false, answers_open_ = false, answers_ran_ = false;
    u64 requests_at_ = 0, answers_at_ = 0, answers_closed_ = 0, closing_since_ = 0, clock_on_ = 0;
    u64 switch_at_[2] = {}, clock_ran_ = 0, reset_changed_ = 0;
    bool pin180_out_ = false, pin180_high_ = false;
    Pulls pulls_;
    bool id_seen_ = false, sleep_seen_awake_ = false, noted_ = false, noted_votes_ = false;
    bool normal_use_ = false;  // 0x070 = 5 was written since power-on
    bool chip_seen_ = false, rc_done_ = false, adjusted_ = false, first18_ = false, first1c_ = false, fused_ = false, clock_seen_ = false;
    u32 looks_ = 0, transfers_ = 0, link_value_ = 0;
    u64 link_until_ = 0, fuse_until_ = 0, wake_at_ = 0, clock_at_ = 0, rc_since_ = 0, paths_since_ = 0, pll1_on_ = 0, pll2_on_ = 0;
    u64 fw_until_[32] = {}, lock_since_[32] = {}, fw_turn_[32] = {}, turn_ = 1;
    bool ours_[32] = {};
    u32 fuse_[4];
    u64 calls_ops_ = 0, call_began_ = 0;
};

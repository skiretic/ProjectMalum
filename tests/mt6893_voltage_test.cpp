/* SPDX-License-Identifier: MIT */
/* Test of mt6893_voltage.hpp on the Mac, against a strict model of the measuring block. All fuse words and answers are
 * invented. The expected numbers stand here on their own; none is taken from the code under test. */
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <random>
#include <set>
#include <string>
#include <type_traits>
#include <vector>

#include "malum_platform.hpp"
/* The kext's time and log are replaced by the ones below. */
#define now_usec test_now_usec
#define udelay test_udelay
#define klog test_klog
#define wait_us_until test_wait_us_until
namespace malum {
uint64_t now_usec() noexcept;
void udelay(uint32_t us) noexcept;
template <typename... Args> void klog(const char *format, Args... args) noexcept;
namespace platform {
template <typename Pred> bool wait_us_until(uint64_t timeout_us, uint32_t step_us, Pred &&pred) noexcept;
} // namespace platform
} // namespace malum
#include "mt6893_voltage.hpp"

using namespace malum::mt6893_voltage;
using malum::mt6893_clock_start::kStock;
using malum::mt6893_clock_start::kTable;
using malum::mt6893_clock_start::Volts;

/* ---- Bookkeeping ---- */
static unsigned g_checks, g_failed;
static std::string g_case;
static void check(bool good, const std::string &what) {
    ++g_checks;
    if (good) return;
    if (++g_failed <= 25) printf("FAILED: %s: %s\n", g_case.c_str(), what.c_str());
}
static bool same(const char *a, const char *b) {
    return a && b && std::string(a) == b;
}
static bool has(const char *text, const char *part) {
    return text && std::string(text).find(part) != std::string::npos;
}

/* ---- Time and log ---- */
static uint64_t g_now = 5000000, g_oversleep = 0; /* a thread can wake up late */
static std::string g_log;
namespace malum {
uint64_t now_usec() noexcept {
    return g_now;
}
void udelay(uint32_t us) noexcept {
    g_now += us + g_oversleep;
}
template <typename... Args> void klog(const char *format, Args... args) noexcept {
    static_assert(sizeof...(args) <= 10, "klog takes 10 values");
    static_assert(((std::is_same_v<Args, uint32_t> || std::is_convertible_v<Args, const char *>) && ...));
    char line[400];
    if constexpr (sizeof...(args) == 0)
        snprintf(line, sizeof line, "%s", format);
    else
        snprintf(line, sizeof line, format, args...);
    g_log += line;
}
namespace platform {
template <typename Pred> bool wait_us_until(uint64_t timeout_us, uint32_t step_us, Pred &&pred) noexcept {
    const uint64_t begin = g_now;
    for (;;) {
        if (pred()) return true;
        if (g_now - begin >= timeout_us) return false;
        g_now += step_us;
    }
}
} // namespace platform
} // namespace malum
/* It has to build with the driver's own type too. */
extern "C" uintptr_t kpi_ml_io_map(uint64_t, uint64_t) {
    return 0;
}
template const char *malum::mt6893_voltage::ask_block(const malum::MmioRegion &, const uint32_t (&)[14],
                                                      Said &) noexcept;
template bool malum::mt6893_voltage::compare_with_linux(const malum::MmioRegion *,
                                                        const uint32_t (&)[4][16]) noexcept;

/* ---- The specification's invented numbers ---- */
using Fuses = uint32_t[14];
static const Fuses kFuses = {0x00000002, 0x38B96017, 0x3FAE631C, 0,          0x4D986926, 0x548D6C2B, 0, 0,
                             0x696C753A, 0x7061783F, 0x77567B44, 0x7E4B7E49, 0x8540814E, 0x8C358453};
struct Row {
    unsigned word, det, c00, c04, c18, fast, slow, first, last;
};
/* In the order in which they have to be asked. */
static const Row kRows[9] = {
    {2, 0, 0xAE3F, 0x101C06, 0x3299, 62, 20, 4, 15},  {1, 0, 0xB938, 0x101706, 0xA3C8, 84, 66, 0, 3},
    {5, 1, 0x8D54, 0x102B06, 0x1143, 60, 22, 6, 15},  {4, 1, 0x984D, 0x102606, 0x4864, 90, 65, 0, 5},
    {9, 2, 0x6170, 0x103F06, 0x215B, 69, 21, 7, 15},  {8, 2, 0x6C69, 0x103A06, 0x6182, 92, 66, 0, 6},
    {12, 3, 0x4085, 0x104E06, 0x3477, 64, 25, 6, 15}, {11, 3, 0x4B7E, 0x104906, 0x7E8C, 76, 67, 2, 5},
    {10, 3, 0x5677, 0x104406, 0x9AAA, 82, 80, 0, 1}};
static const unsigned kWanted[4][16] = {
    {151, 143, 139, 133, 129, 128, 128, 124, 117, 114, 111, 108, 104, 101, 98, 96},
    {157, 156, 150, 145, 138, 132, 127, 125, 123, 122, 122, 117, 114, 109, 103, 103},
    {159, 158, 153, 149, 142, 138, 136, 136, 135, 130, 124, 124, 119, 114, 106, 96},
    {149, 147, 143, 140, 137, 134, 131, 128, 128, 124, 121, 117, 113, 110, 105, 97}};
static const unsigned kC88[4] = {0xBA98000F, 0x05400007, 0x00010001, 0xBA98000F};
static const unsigned kFixed[][2] = {{0xC08, 0x358C}, {0xC10, 1},          {0xC14, 0x00555555},
                                     {0xC1C, 0},      {0xC20, 0x991801FE}, {0xC28, 0xA28},
                                     {0xC2C, 0xFFFF}, {0xC34, 0x80000000}, {0xC3C, 0},
                                     {0xC5C, 0x5F01}, {0xC64, 0x87}};
static Said example() {
    Said s = {};
    for (const Row &r : kRows)
        s.of[r.word] = {uint8_t(r.fast), uint8_t(r.slow)};
    return s;
}
static constexpr Volts at_compile_time() {
    Said s = {};
    s.of[1] = {84, 66}, s.of[2] = {62, 20}, s.of[4] = {90, 65}, s.of[5] = {60, 22}, s.of[8] = {92, 66};
    s.of[9] = {69, 21}, s.of[10] = {82, 80}, s.of[11] = {76, 67}, s.of[12] = {64, 25};
    Volts v = {};
    return make_volts(s, v) == nullptr && number_of(s) != 0 ? v : Volts{};
}
static_assert(at_compile_time().steps[0][0] == 151 && at_compile_time().steps[3][15] == 97);

/* ---- The model of the block ---- */
static const uint32_t kOldChoice = 0x0ABC0102;
struct Chip {
    struct Bank {
        uint32_t reg[0x90 / 4];
        uint32_t events = 0, mode = 0;
        uint64_t ready_at = 0, off_at = 0;
        bool running = false, answered = false;
    } bank[4];
    uint32_t choice = kOldChoice, copy_address = 0;
    std::vector<uint32_t> copy;
    bool copy_maps = true, confirmed = false;
    unsigned accesses = 0, writes = 0, bank_writes = 0, maps = 0;
    uint32_t last_write = 0;
    std::vector<unsigned> asked;
    std::vector<std::string> wrong;
    /* Faults to play, by position in the order of questions (-1: none). */
    int silent_at = -1, event_at = -1, mode_at = -1, answer_at = -1, choice_moves_at = -1;
    uint32_t event_bits = 1, mode_reads = 0, bad_answer = 0, junk = 0xDEAD0000, takes_us = 1000;
    int stays_on = -1, stays_on_after = 0, no_choice_of = -1, no_choice_after = 0, sticky_events = -1;
    unsigned choice_dies_after = ~0u, choices = 0; /* writes to 0xF00 that still work */
    int zeros_in_reports = -1;
    bool answers_from_said = false;
    Said said = example();

    Chip() {
        for (unsigned d = 0; d < 4; ++d) {
            for (unsigned i = 0; i < 0x90 / 4; ++i)
                bank[d].reg[i] = 0xBAD00000 + d * 256 + i;
            bank[d].reg[0x5C / 4] = 0x1100 + d;
        }
    }
    void bad(const std::string &s) { wrong.push_back(s); }
    int at() const { return int(asked.size()) - 1; }
    void tick(Bank &b, unsigned d) {
        if (!b.running || b.answered || g_now < b.ready_at || at() == silent_at) return;
        b.answered = true;
        b.events |= at() == event_at ? event_bits : 1;
        if (at() == mode_at) b.mode = mode_reads;
        if (at() == choice_moves_at) choice = (choice & ~7u) | ((d + 1) & 3);
    }
    Bank *banked(uint32_t off, bool writing) {
        static const std::set<uint32_t> known = {0xC00, 0xC04, 0xC08, 0xC10, 0xC14, 0xC18,
                                                 0xC1C, 0xC20, 0xC28, 0xC2C, 0xC34, 0xC38,
                                                 0xC3C, 0xC54, 0xC5C, 0xC64, 0xC6C, 0xC88};
        if (!known.count(off)) {
            bad("access to a foreign register");
            return nullptr;
        }
        if (writing && off == 0xC6C) bad("write to the answer");
        if (!confirmed) bad("detector used without reading the choice back");
        const uint32_t d = choice & 7;
        if (d > 3) {
            bad("no such detector");
            return nullptr;
        }
        return &bank[d];
    }
    uint32_t read(uint32_t off) {
        ++accesses;
        if (off % 4) bad("not aligned");
        if (off == 0xF00) {
            confirmed = true;
            return choice;
        }
        if (off == 0xF20) return copy_address;
        if (off == 0xF08) {
            uint32_t v = 0xFFFFFFFF;
            for (unsigned d = 0; d < 4; ++d) {
                tick(bank[d], d);
                if (bank[d].events & bank[d].reg[0x5C / 4]) v &= ~(1u << d);
            }
            return zeros_in_reports >= 0 ? v & ~(1u << zeros_in_reports) : v;
        }
        Bank *b = banked(off, false);
        if (!b) return 0;
        if (off == 0xC38) return b->mode;
        if (off == 0xC54) return b->events;
        if (off == 0xC6C) {
            if (b->events != 1 || (b->mode & 7) != 5) bad("answer read without a good end");
            for (const Row &r : kRows)
                if (!asked.empty() && r.word == asked.back()) {
                    if (at() == answer_at) return junk | bad_answer;
                    return junk | uint32_t(said.of[r.word].slow) << 8 | said.of[r.word].fast;
                }
            return 0;
        }
        return b->reg[(off - 0xC00) / 4];
    }
    void start(Bank &b, uint32_t d) {
        const Row *q = nullptr;
        for (const Row &r : kRows)
            if (r.det == d && b.reg[0x18 / 4] == r.c18) q = &r;
        if (!q) {
            bad("unknown question");
            return;
        }
        if (b.reg[0] != q->c00 || b.reg[1] != q->c04) bad("wrong fuse bits");
        for (const auto &f : kFixed)
            if (b.reg[(f[0] - 0xC00) / 4] != f[1]) bad("wrong setting " + std::to_string(f[0]));
        if (b.reg[0x88 / 4] != kC88[d]) bad("wrong 0xC88");
        if ((choice & ~7u) != 0x0FFF0100) bad("wrong rest in 0xF00");
        if (b.events) bad("old events at the start");
        for (Bank &o : bank) {
            if (o.running) bad("second question while one runs");
            if (o.off_at && g_now - o.off_at < 200) bad("no pause between questions");
        }
        for (unsigned w : asked)
            if (w == q->word) bad("asked twice");
        asked.push_back(q->word);
        if (asked.size() <= 9 && kRows[asked.size() - 1].word != q->word)
            bad("other order than on the device");
        b.running = true, b.answered = false, b.ready_at = g_now + takes_us, b.mode = 5;
    }
    void write(uint32_t off, uint32_t v) {
        ++accesses, ++writes;
        last_write = off;
        if (off % 4) bad("not aligned");
        if (off == 0xF00) {
            confirmed = false;
            if (choices++ >= choice_dies_after) return;
            if (no_choice_of >= 0 && int(v & 7) == no_choice_of && int(asked.size()) >= no_choice_after &&
                v != kOldChoice)
                return;
            choice = v;
            return;
        }
        if (off == 0xF08 || off == 0xF20) {
            bad("write to a register that is only read");
            return;
        }
        ++bank_writes;
        Bank *b = banked(off, true);
        if (!b) return;
        const uint32_t d = choice & 7;
        if (off == 0xC38) {
            if (v == 5) return start(*b, d);
            if (v != 0) return bad("unknown mode");
            if (int(d) == stays_on && int(asked.size()) >= stays_on_after) return;
            if (b->running) b->off_at = g_now;
            b->mode = 0, b->running = false;
        } else if (off == 0xC54) {
            if (int(d) != sticky_events) b->events &= ~v;
        } else {
            if (b->running && off != 0xC5C) bad("setting changed while it runs");
            b->reg[(off - 0xC00) / 4] = v;
        }
    }
    /* The state that has to be left behind. */
    bool as_found(uint32_t old = kOldChoice) const {
        bool good = choice == old && last_write == 0xF00;
        for (unsigned d = 0; d < 4; ++d)
            good = good && bank[d].mode == 0 && bank[d].events == 0 && !bank[d].running &&
                   bank[d].reg[0x5C / 4] == 0x1100 + d;
        return good;
    }
};
static Chip *g_chip;
struct Model { /* a Region: the block, or the memory with the second copy */
    Chip *chip = nullptr;
    bool memory = false;
    size_t bytes = 0;
    bool map(uint64_t phys, size_t size) noexcept {
        ++g_chip->maps;
        if (phys != 0x5FF60000) g_chip->bad("wrong place mapped");
        if (!g_chip->copy_maps) return false;
        chip = g_chip, memory = true, bytes = size;
        return true;
    }
    uint32_t rd32(uint32_t off) const noexcept {
        if (!chip) {
            g_chip->bad("read without a mapping");
            return 0;
        }
        if (!memory) return chip->read(off);
        if (off % 4 || off + 4 > bytes) {
            chip->bad("read outside of the mapping");
            return 0;
        }
        return off / 4 < chip->copy.size() ? chip->copy[off / 4] : 0x77777777;
    }
    void wr32(uint32_t off, uint32_t v) const noexcept {
        if (!chip || memory) {
            g_chip->bad("write to memory");
            return;
        }
        chip->write(off, v);
    }
};
struct Result {
    const char *why;
    Said said;
    uint64_t us;
};
static bool all_zero(const Said &s) {
    for (const Ends &e : s.of)
        if (e.fast || e.slow) return false;
    return true;
}
static Result ask(Chip &chip, const Fuses &fuses = kFuses) {
    g_chip = &chip;
    Model block;
    block.chip = &chip;
    Result r = {};
    for (Ends &e : r.said.of)
        e = {99, 98};
    const uint64_t begin = g_now;
    r.why = ask_block(block, fuses, r.said);
    r.us = g_now - begin;
    for (const std::string &w : chip.wrong)
        check(false, "model: " + w);
    check(r.us < 1000000, "below 1 s");
    if (r.why) check(all_zero(r.said), "no answers behind a reason");
    return r;
}

/* ---- Part 1: asking ---- */
static void test_asking() {
    g_case = "all well";
    uint32_t number = 0;
    for (uint32_t junk : {0xDEAD0000u, 0u, 0xFFFF0000u}) {
        Chip c;
        c.junk = junk;
        c.bank[2].events = 0x40; /* left over from somebody */
        const Result r = ask(c);
        check(!r.why, "accepted");
        check(c.asked.size() == 9, "nine questions");
        check(c.as_found(), "block as found");
        const Said e = example();
        for (unsigned n = 0; n < 14; ++n)
            check(r.said.of[n].fast == e.of[n].fast && r.said.of[n].slow == e.of[n].slow,
                  "answer " + std::to_string(n));
        Volts v = {};
        check(!make_volts(r.said, v), "table made");
        for (unsigned d = 0; d < 4; ++d)
            for (unsigned i = 0; i < 16; ++i)
                check(v.steps[d][i] == kWanted[d][i], "row " + std::to_string(d) + "/" + std::to_string(i));
        if (!number) number = number_of(r.said);
        check(number == number_of(r.said) && number == number_of(e), "same number");
    }
    g_case = "slow answers";
    {
        Chip c;
        c.takes_us = 99000;
        check(!ask(c).why && c.as_found(), "99 ms each is still good");
    }

    g_case = "fuse words";
    for (unsigned n : {0u, 1u, 2u, 4u, 5u, 8u, 9u, 10u, 11u, 12u, 13u})
        for (uint32_t bad : {0u, n ? 0xFFFFFFFFu : 0xFFFFFF01u}) {
            Fuses f;
            std::copy(kFuses, kFuses + 14, f);
            f[n] = bad;
            Chip c;
            check(ask(c, f).why && c.accesses == 0 && c.maps == 0,
                  "refused untouched, word " + std::to_string(n));
        }
    for (uint32_t version : {2u, 3u, 0xFFu, 0xABCDEF02u}) {
        Fuses f;
        std::copy(kFuses, kFuses + 14, f);
        f[0] = version;
        Chip c;
        check(!ask(c, f).why, "version is good");
    }
    for (unsigned n : {3u, 6u, 7u})
        for (uint32_t any : {0u, 0xFFFFFFFFu, 0x12345678u}) {
            Fuses f;
            std::copy(kFuses, kFuses + 14, f);
            f[n] = any;
            Chip c;
            const Result r = ask(c, f);
            check(!r.why && number_of(r.said) == number, "words 3, 6, 7 do not matter");
        }

    g_case = "busy detector";
    for (unsigned d = 0; d < 4; ++d)
        for (uint32_t mode : {1u, 2u, 5u, 7u, 0xF4u}) {
            Chip c;
            c.bank[d].mode = mode;
            c.bank[d].events = 2;
            check(has(ask(c).why, "in use"), "refused");
            check(c.bank_writes == 0 && c.choice == kOldChoice && c.last_write == 0xF00,
                  "only 0xF00, and back");
            check(c.bank[d].mode == mode && c.bank[d].events == 2, "the detector goes on");
        }

    g_case = "second copy";
    const auto with_copy = [](Chip &c, uint32_t head) {
        c.copy_address = 0x5FF00000;
        c.copy.assign(kFuses, kFuses + 14);
        c.copy.insert(c.copy.begin(), head);
    };
    for (uint32_t head : {0xA5000E00u, 0xA5FF0EFFu, 0xA5001400u, 0xA500FF00u}) {
        Chip c;
        with_copy(c, head);
        check(!ask(c).why && c.maps == 1, "the same words");
        for (unsigned n = 0; n < 14; ++n) {
            Chip o;
            with_copy(o, head);
            o.copy[1 + n] ^= 0x100;
            check(has(ask(o).why, "differs") && o.writes == 0, "word differs: " + std::to_string(n));
        }
    }
    for (int kind = 0; kind < 4; ++kind) {
        Chip c;
        with_copy(c, kind == 0 ? 0xA4000E00 : kind == 1 ? 0xA5FF00FF : kind == 2 ? 0x00000E00 : 0xA5000E00);
        c.copy[2] ^= 1;
        if (kind == 3) c.copy[1] = 0;
        check(!ask(c).why && c.as_found(), "ignored copy");
    }
    for (uint32_t words : {1u, 13u}) {
        Chip c;
        with_copy(c, 0xA5000000 | words << 8);
        check(ask(c).why && c.writes == 0, "copy with too few words");
    }
    for (uint32_t address : {1u, 0x5FF00004u, 0x5FE00000u, 0xFFFFFFFFu}) {
        Chip c;
        with_copy(c, 0xA5000E00);
        c.copy_address = address;
        check(ask(c).why && c.writes == 0 && c.maps == 0, "unknown address");
    }
    {
        Chip c;
        with_copy(c, 0xA5000E00);
        c.copy_maps = false;
        check(ask(c).why && c.writes == 0, "cannot be mapped");
    }

    for (int n = 0; n < 9; ++n) {
        const std::string where = "question " + std::to_string(n) + ": ";
        g_case = where + "never answered";
        {
            Chip c;
            c.silent_at = n;
            const Result r = ask(c);
            check(has(r.why, "does not finish"), "text");
            check(int(c.asked.size()) == n + 1 && c.as_found(), "no more questions, block as found");
            check(r.us >= 90000 && r.us < 101000u + unsigned(n) * 1500u, "time");
        }
        g_case = where + "event";
        for (int bit = 1; bit < 32; ++bit)
            for (uint32_t with : {0u, 1u}) {
                Chip c;
                c.event_at = n;
                c.event_bits = 1u << bit | with;
                const Result r = ask(c);
                /* An event that is not reported and comes alone cannot be seen: then it is a timeout. */
                const bool seen = with || (0x5F01u >> bit & 1u);
                check(has(r.why, seen ? "reports an error" : "does not finish"),
                      "text for bit " + std::to_string(bit));
                check(int(c.asked.size()) == n + 1 && c.as_found(), "block as found");
            }
        g_case = where + "reported without an event";
        {
            Chip c;
            c.zeros_in_reports = int(kRows[n].det);
            c.takes_us = 50000;
            check(has(ask(c).why, "reports an error") && c.as_found(), "done must be there");
        }
        g_case = where + "mode at the end";
        for (uint32_t mode : {0u, 1u, 4u, 7u}) {
            Chip c;
            c.mode_at = n, c.mode_reads = mode;
            check(has(ask(c).why, "reports an error") && c.as_found(), "refused, as found");
        }
        {
            Chip c;
            c.mode_at = n, c.mode_reads = 0x80000105;
            check(!ask(c).why, "only the low bits of the mode count");
        }
        g_case = where + "senseless answer";
        for (uint32_t answer : {0x0000u, 0x0040u, 0x4000u, 0x4140u, 0xFF01u}) {
            Chip c;
            c.answer_at = n, c.bad_answer = answer;
            check(has(ask(c).why, "makes no sense") && int(c.asked.size()) == n + 1 && c.as_found(),
                  "refused, as found");
        }
        {
            Chip c;
            c.answer_at = n, c.bad_answer = 0x4040;
            check(!ask(c).why, "equal ends are an answer");
        }
        g_case = where + "choice moves";
        {
            Chip c;
            c.choice_moves_at = n;
            check(has(ask(c).why, "choice") && c.as_found(), "refused, as found");
        }
    }

    g_case = "a detector stays on";
    for (int d = 0; d < 4; ++d)
        for (int after = 1; after <= 9; ++after) {
            Chip c;
            c.stays_on = d, c.stays_on_after = after;
            bool hit = false;
            for (int i = after - 1; i < 9; ++i)
                hit = hit || int(kRows[i].det) == d;
            if (!hit) continue;
            const Result r = ask(c);
            check(has(r.why, "switch off"), "refused");
            check(c.choice == kOldChoice && c.last_write == 0xF00, "0xF00 back");
            for (unsigned o = 0; o < 4; ++o) {
                check(int(o) == d || c.bank[o].mode == 0, "the others are off");
                check(c.bank[o].reg[0x5C / 4] == 0x1100 + o, "0xC5C back");
                check(c.bank[o].events == 0, "events cleared");
            }
        }
    g_case = "one detector is lost, the others are still tidied";
    for (int d = 0; d < 3; ++d) {
        Chip c;
        c.no_choice_of = d, c.no_choice_after = 9;
        check(has(ask(c).why, "cannot be chosen"), "refused");
        for (int o = 0; o < 4; ++o)
            check(c.bank[o].mode == 0 && c.bank[o].events == 0 &&
                      (o == d || c.bank[o].reg[0x5C / 4] == 0x1100u + unsigned(o)),
                  "detector " + std::to_string(o));
        check(c.choice == kOldChoice, "0xF00 back");
    }
    g_case = "the thread wakes up late";
    {
        Chip c, o;
        g_oversleep = 120000;
        check(has(ask(c).why, "in time") && c.as_found(), "stops before 1 s");
        g_oversleep = 115000;
        o.silent_at = 8;
        check(has(ask(o).why, "does not finish") && o.as_found(), "the last wait is shorter");
        g_oversleep = 0;
    }
    g_case = "events cannot be cleared";
    for (int d = 0; d < 4; ++d)
        for (uint32_t old : {0u, 4u}) {
            Chip c;
            c.sticky_events = d, c.bank[d].events = old;
            check(has(ask(c).why, "cannot be cleared") && c.choice == kOldChoice, "refused");
            check(c.wrong.empty(), "never started with old events");
        }

    g_case = "choice does not read back";
    for (int d = 0; d < 4; ++d) {
        Chip c;
        c.no_choice_of = d;
        if (d == 2) c.choice = 0x0ABC0101; /* so that the old one is another detector */
        check(has(ask(c).why, "cannot be chosen"), "refused");
        check(c.bank_writes == 0, "nothing written behind it");
    }
    /* The choice stops working at any later moment, so the clean-up cannot reach every detector. */
    for (unsigned n = 0; n < 18; ++n) {
        Chip c;
        c.choice_dies_after = n;
        const Result r = ask(c);
        if (n < 17)
            check(has(r.why, "cannot be chosen"), "dies after " + std::to_string(n));
        else
            check(has(r.why, "old choice"), "0xF00 does not come back");
        if (n < 4) check(c.bank_writes == 0, "nothing written");
        for (const auto &b : c.bank)
            check(b.mode == 0, "off");
        check(c.last_write == 0xF00, "0xF00 last");
    }
}

/* ---- Part 2: calculating ---- */
static unsigned g_percent[4][16];
static const unsigned kColdFrom[4] = {6, 10, 11, 8};
static bool lower_than_maker(const Volts &v) {
    for (unsigned d = 0; d < 4; ++d)
        for (unsigned i = 0; i < 16; ++i)
            if (v.steps[d][i] < kStock.steps[d][i]) return true;
    return false;
}
/* Everything that the specification says about one set of answers, with whole-number products. For a point of the line that
 * is a whole number two values are allowed; `lo` and `hi` are the two tables. */
struct Judged {
    bool refuse = false, unsure = false;
    int lo[4][16], hi[4][16];
};
static Judged judge(const Said &s) {
    Judged j;
    int lo[4][16], hi[4][16];
    for (const Row &q : kRows) {
        const int f = s.of[q.word].fast, w = s.of[q.word].slow;
        const int maker_f = kStock.steps[q.det][q.first], maker_s = kStock.steps[q.det][q.last];
        if (f == 0 || w == 0 || f < w || 64 + f > maker_f + 8 || 64 + w > maker_s + 8) {
            j.refuse = true;
            return j;
        }
        const int span = int(g_percent[q.det][q.first]) - int(g_percent[q.det][q.last]);
        for (unsigned i = q.first; i <= q.last; ++i) {
            int &a = lo[q.det][i], &b = hi[q.det][i];
            if (i == q.first)
                a = b = f;
            else if (i == q.last)
                a = b = w;
            else {
                const int point =
                    w * span + (f - w) * (int(g_percent[q.det][i]) - int(g_percent[q.det][q.last]));
                for (a = 0; a * span < point + span; ++a) {
                }
                for (b = a; (b + 1) * span <= point + 2 * span; ++b) {
                }
                a = std::min(a, f), b = std::min(b, f);
            }
            const int maker = kStock.steps[q.det][i];
            if (64 + b + 3 + 32 < maker)
                j.refuse = true;
            else if (64 + a + 3 + 32 < maker)
                j.unsure = true;
        }
    }
    lo[1][15] = std::max(lo[1][15], lo[1][14]), hi[1][15] = std::max(hi[1][15], hi[1][14]);
    bool gain_lo = false, gain_hi = false;
    for (unsigned d = 0; d < 4; ++d)
        for (int i = 15; i >= 0; --i) {
            const int add = unsigned(i) >= kColdFrom[d] ? 8 : 3, maker = kStock.steps[d][i];
            for (int k = 0; k < 2; ++k) {
                int (&t)[4][16] = k ? j.hi : j.lo;
                int v = std::max(96, 64 + (k ? hi : lo)[d][i] + add);
                if (i < 15) v = std::max(v, t[d][i + 1]);
                t[d][i] = std::min(v, maker);
                (k ? gain_hi : gain_lo) |= t[d][i] < maker;
            }
        }
    if (!gain_lo)
        j.refuse = true;
    else if (!gain_hi)
        j.unsure = true;
    return j;
}
static bool judge_against(const Said &s) {
    Volts v;
    for (auto &d : v.steps)
        for (uint8_t &x : d)
            x = 7;
    const char *why = make_volts(s, v);
    const Judged j = judge(s);
    if (!j.unsure)
        check(j.refuse == (why != nullptr), std::string("accept or refuse: ") + (why ? why : "accepted"));
    for (unsigned d = 0; d < 4; ++d)
        for (unsigned i = 0; i < 16; ++i) {
            const int x = v.steps[d][i];
            if (why) {
                check(x == 7, "out unchanged");
                continue;
            }
            if (j.refuse) continue;
            check(x >= j.lo[d][i] && x <= j.hi[d][i], "row within the rules");
            check(x <= kStock.steps[d][i] && x <= 168 && x >= 96, "limits");
            check(i == 0 || x <= v.steps[d][i - 1], "falls");
        }
    return !why;
}
static void test_calculating() {
    const unsigned reference[4] = {1000, 2600, 2000, 1000};
    for (unsigned d = 0; d < 4; ++d)
        for (unsigned i = 0; i < 16; ++i)
            while (g_percent[d][i] * reference[d] < 100 * (kTable[d][i] & 0xFFFF))
                ++g_percent[d][i];
    g_case = "cold rows";
    for (unsigned d = 0; d < 4; ++d)
        check(inner::kCold.from[d] == kColdFrom[d], "first cold row");
    for (unsigned a = 6; a < 16; ++a)
        for (unsigned b = 10; b < 16; ++b)
            check(malum::mt6893_clock_start::bus_row(16 + a, b, 168) >= 8,
                  "no colder pair picks a faster bus row");

    g_case = "one end at an edge";
    const auto expect = [](const Said &s, const char *part) {
        Volts v = {};
        const char *why = make_volts(s, v);
        check(part ? has(why, part) : !why,
              std::string(part ? part : "accepted") + ", got " + (why ? why : "accepted"));
        judge_against(s);
    };
    for (const Row &q : kRows)
        for (int slow_end = 0; slow_end < 2; ++slow_end) {
            const int maker = kStock.steps[q.det][slow_end ? q.last : q.first] - 64;
            const auto with = [&](int x) {
                Said s = example();
                Ends &e = s.of[q.word];
                (slow_end ? e.slow : e.fast) = uint8_t(x);
                if (e.fast && e.slow && e.fast < e.slow) (slow_end ? e.fast : e.slow) = uint8_t(x);
                return s;
            };
            g_case = "word " + std::to_string(q.word) + (slow_end ? " slow end" : " fast end");
            expect(with(0), "no value");
            {
                Said high = with(maker + 8), higher = with(maker + 9);
                expect(high, nullptr);
                expect(higher, "far above");
            }
            /* 32 steps below with 3 added, and 33. The other end follows only where it has to. */
            expect(with(maker - 35), nullptr);
            expect(with(maker - 36), "far below");
            Said s = example();
            s.of[q.word] = {uint8_t(q.slow), uint8_t(q.slow + 1)};
            expect(s, "slower clock");
        }
    g_case = "far below only between the ends";
    {
        /* A55 row 3 to 0: ends just inside, and a row between them measured by the independent judge. */
        unsigned refused = 0;
        for (int f = 61; f < 70; ++f)
            for (int w = 46; w <= f; ++w) {
                Said s = example();
                s.of[1] = {uint8_t(f), uint8_t(w)};
                refused += !judge_against(s);
            }
        for (int f = 41; f < 60; ++f)
            for (int w = 5; w <= f; ++w) {
                Said s = example();
                s.of[2] = {uint8_t(f), uint8_t(w)};
                refused += !judge_against(s);
            }
        check(refused > 0, "some are refused");
    }
    g_case = "nothing gained";
    {
        Said s = {};
        for (const Row &q : kRows)
            s.of[q.word] = {uint8_t(kStock.steps[q.det][q.first] - 56),
                            uint8_t(kStock.steps[q.det][q.last] - 56)};
        Volts v = {};
        check(same(make_volts(s, v), "nothing gained"), "text");
        judge_against(s);
        s.of[1].fast = uint8_t(s.of[1].fast - 12); /* one step gained in one row */
        check(!make_volts(s, v) && lower_than_maker(v), "one row is enough");
        judge_against(s);
    }
    g_case = "equal ends";
    for (const Row &q : kRows) {
        const int x = std::min(int(kStock.steps[q.det][q.last]) - 56, int(q.fast));
        Said s = example();
        s.of[q.word] = {uint8_t(x), uint8_t(x)};
        const inner::Question *mine = nullptr;
        for (const auto &p : inner::kQuestions.at)
            if (p.word == q.word) mine = &p;
        for (unsigned i = q.first + 1; mine && i < q.last; ++i)
            check(inner::value_between(s.of[q.word], *mine, g_percent[q.det][i]) == unsigned(x),
                  "same value between");
        judge_against(s);
    }
    g_case = "lowest voltage";
    {
        Said s = example();
        s.of[9].slow = 5;
        Volts v = {};
        check(!make_volts(s, v) && v.steps[2][15] == 96, "600 mV");
    }

    g_case = "random answers";
    std::mt19937 rng(20260);
    unsigned accepted = 0, refused = 0, whole = 0;
    for (unsigned n = 0; n < 200000; ++n) {
        Said s = {};
        const unsigned kind = n % 4;
        for (const Row &q : kRows) {
            const int mf = kStock.steps[q.det][q.first] - 64, ms = kStock.steps[q.det][q.last] - 64;
            const auto around = [&](int middle, int below, int up) {
                return uint8_t(std::max(0, middle - below + int(rng() % unsigned(below + up + 1))));
            };
            Ends e;
            if (kind == 0)
                e = {around(mf, 30, 6), around(ms, 30, 6)};
            else if (kind == 1)
                e = {around(mf, 2, 8), around(ms, 2, 8)};
            else if (kind == 2)
                e = {around(mf, 36, 9), around(ms, 36, 9)};
            else
                e = {uint8_t(rng()), uint8_t(rng())};
            if (kind != 3 && e.fast < e.slow && rng() % 64) std::swap(e.fast, e.slow);
            if (kind != 3 && 64 + e.slow > kStock.steps[q.det][q.last] + 8 && rng() % 64)
                e.slow = uint8_t(ms);
            s.of[q.word] = e;
        }
        judge_against(s) ? ++accepted : ++refused;
        whole += judge(s).unsure;
    }
    printf("random answers: %u accepted, %u refused, %u with a choice between accepting and refusing\n",
           accepted, refused, whole);
    check(accepted > 40000 && refused > 40000, "both kinds occur");

    g_case = "number";
    const Said e = example();
    /* Redone from the comment alone. */
    uint64_t by_hand = 0;
    for (unsigned w : {1, 2, 4, 5, 8, 9, 10, 11, 12})
        for (unsigned x : {unsigned(e.of[w].fast), unsigned(e.of[w].slow)})
            by_hand = (by_hand * 1000003 + x) % 2147483647;
    check(number_of(e) == by_hand + 1, "as the comment says");
    std::vector<unsigned> at;
    for (const Row &q : kRows)
        at.push_back(q.word * 2), at.push_back(q.word * 2 + 1);
    const auto end = [](Said &s, unsigned i) -> uint8_t & {
        return i % 2 ? s.of[i / 2].slow : s.of[i / 2].fast;
    };
    for (unsigned round = 0; round < 500; ++round) {
        Said s = {};
        for (unsigned i : at)
            end(s, i) = round == 0 ? 0 : round == 1 ? 255 : uint8_t(rng());
        const uint32_t n = number_of(s);
        check(n >= 1 && n <= 0x7FFFFFFF, "range");
        for (unsigned i : at) {
            for (int step : {1, 255}) {
                Said o = s;
                end(o, i) = uint8_t(end(o, i) + step);
                check(number_of(o) != n, "one end changed");
            }
            for (unsigned k : at) {
                Said o = s;
                std::swap(end(o, i), end(o, k));
                if (end(s, i) != end(s, k)) check(number_of(o) != n, "two ends changed places");
            }
        }
    }
}

/* ---- Part 3: comparing ---- */
using Rows = uint32_t[4][16];
/* Linux's table for these answers. `extra`: the maker's rounding goes one step above the line rounded up. */
static void linux_table(const Said &s, int t, bool extra, Rows &rows) {
    int v[4][16];
    for (const Row &q : kRows) {
        const int f = s.of[q.word].fast, w = s.of[q.word].slow;
        const int span = int(g_percent[q.det][q.first]) - int(g_percent[q.det][q.last]);
        for (unsigned i = q.first; i <= q.last; ++i) {
            const int point = (f - w) * (int(g_percent[q.det][i]) - int(g_percent[q.det][q.last]));
            int x = 0;
            while (x * span < point)
                ++x;
            v[q.det][i] = i == q.first ? f : i == q.last ? w : std::min(f, w + x + (extra ? 1 : 0));
        }
    }
    v[1][15] = v[1][14];
    for (unsigned d = 0; d < 4; ++d)
        for (int i = 15; i >= 0; --i) {
            int x = std::max(88, 64 + v[d][i] + t);
            x = std::min(x, int(kStock.steps[d][i]) + (t == 8 ? 8 : 0));
            if (i < 15) x = std::max(x, int(rows[d][i + 1] >> 16));
            rows[d][i] = uint32_t(x) << 16 | (kTable[d][i] & 0xFFFF);
        }
}
static void leave_question(Chip &c, const Row &q, const Said &s) {
    auto &b = c.bank[q.det];
    c.choice = 0x0FFF0100 | q.det;
    for (const auto &f : kFixed)
        b.reg[(f[0] - 0xC00) / 4] = f[1];
    b.reg[0] = q.c00, b.reg[1] = q.c04, b.reg[0x18 / 4] = q.c18, b.reg[0x88 / 4] = kC88[q.det];
    b.reg[0x6C / 4] = 0x5A5A0000u | uint32_t(s.of[q.word].slow) << 8 | s.of[q.word].fast;
}
struct Finished { /* a block that has come to rest: it can only be read */
    const Chip *chip = nullptr;
    bool map(uint64_t, size_t) noexcept {
        check(false, "compare maps something");
        return false;
    }
    uint32_t rd32(uint32_t off) const noexcept {
        if (off == 0xF00) return chip->choice;
        if (off < 0xC00 || off > 0xC88 || off % 4) {
            check(false, "compare reads elsewhere");
            return 0;
        }
        const auto &b = chip->bank[chip->choice & 3];
        return off == 0xC38 ? b.mode : off == 0xC54 ? b.events : b.reg[(off - 0xC00) / 4];
    }
    void wr32(uint32_t, uint32_t) const noexcept { check(false, "compare writes"); }
};
static bool compare(const Chip *chip, const Rows &rows) {
    g_log.clear();
    Finished f;
    f.chip = chip;
    const bool good = compare_with_linux(chip ? &f : nullptr, rows);
    /* The crash report keeps only lines that begin like this. */
    const std::string first_word = "[MT6893-CPU] COMPARE: ";
    check(!g_log.empty() && g_log.back() == '\n', "whole lines");
    for (size_t p = 0; p < g_log.size(); p = g_log.find('\n', p) + 1)
        check(g_log.compare(p, first_word.size(), first_word) == 0, "first word of a line");
    return good;
}
static bool logged(const std::string &part) {
    return g_log.find(part) != std::string::npos;
}
static void test_comparing() {
    const Said e = example();
    Rows rows;
    for (int t : {0, 3, 8})
        for (bool extra : {false, true})
            for (const Row &q : kRows) {
                g_case = "compare, t " + std::to_string(t) + ", word " + std::to_string(q.word);
                Chip c;
                leave_question(c, q, e);
                linux_table(e, t, extra, rows);
                check(compare(&c, rows), "true\n" + g_log);
                check(logged("question " + std::to_string(q.word) + " fits with " + std::to_string(t) +
                             " steps"),
                      "the t");
            }
    /* When Linux is done, all of 0xF00 and each 0xC5C are as they were before it. */
    for (int t : {0, 3, 8})
        for (const Row &q : kRows)
            for (uint32_t rest : {0u, 0x0ABC0100u, 0xFFFFFFF8u, 0x00000008u})
                for (uint32_t reported : {0u, 0x1100u, 0x5F00u, 0xFFFFFFFFu}) {
                    g_case = "compare, put back by Linux, t " + std::to_string(t) + ", word " +
                             std::to_string(q.word);
                    Chip c;
                    leave_question(c, q, e);
                    c.choice = rest | q.det;
                    c.bank[q.det].reg[0x5C / 4] = reported;
                    linux_table(e, t, true, rows);
                    check(compare(&c, rows), "true\n" + g_log);
                    check(logged("question " + std::to_string(q.word) + " fits with " + std::to_string(t) +
                                 " steps"),
                          "the t");
                    check(!logged("ours is"), "no finding");
                    c.bank[q.det].reg[0x64 / 4] ^= 1;
                    check(!compare(&c, rows) && logged("0xc64 is 0x86, ours is 0x87"),
                          "another setting still counts");
                }
    const Row &one = kRows[1]; /* fuse word 1 */
    linux_table(e, 0, false, rows);
    Chip c;
    leave_question(c, one, e);
    g_case = "compare, both tables";
    check(compare(&c, rows), "true");
    /* Linux's row 0 is 148 steps, 925 mV; ours 151, 943.75 mV. */
    check(logged("A55 from row 0: 925/943 "), "side by side");
    {
        unsigned lines = 0;
        for (size_t p = 0; (p = g_log.find(" from row ", p)) != std::string::npos; ++p)
            ++lines;
        check(lines == 16, "all rows");
    }
    g_case = "compare, one row higher";
    /* With t = 0 the slow ends of words 2 and 9 lie under Linux's lowest voltage, so these lines can only be checked for "not
     * lower"; always so for word 5 (row 15) and word 8 (its slow end was raised). All other lines must show every such row. */
    for (int t : {0, 3, 8}) {
        Rows good_rows;
        linux_table(e, t, false, good_rows);
        for (const Row &q : kRows) {
            const bool strict = q.word != 5 && q.word != 8 && (64 + int(q.slow) + t > 88);
            for (unsigned i = q.first + 1; i < q.last; ++i) {
                Rows other;
                std::copy(&good_rows[0][0], &good_rows[0][0] + 64, &other[0][0]);
                other[q.det][i] += 3u << 16;
                const bool good = compare(&c, other);
                const std::string where =
                    "t " + std::to_string(t) + " word " + std::to_string(q.word) + " row ";
                check(!strict || !good, where + std::to_string(i) + " found");
                /* If the row jumps over its faster neighbor, that one is named; for the A78's row 14 it is row 15. */
                check(good || logged("row " + std::to_string(i)) || logged("row " + std::to_string(i - 1)) ||
                          (q.word == 5 && i == 14 && logged("A78 row 15 is not like")),
                      "named");
                check(good || !logged("nothing contradicts"), "last line");
            }
        }
    }
    g_case = "compare, one row lower";
    {
        Rows warm, other;
        linux_table(e, 8, false, warm);
        const auto again = [&] { std::copy(&warm[0][0], &warm[0][0] + 64, &other[0][0]); };
        again();
        other[0][8] -= 2u << 16; /* ours is 1 above Linux's, so now 3 */
        check(!compare(&c, other) && logged("too high"), "found");
        again();
        other[0][8] -= 1u << 16;
        check(compare(&c, other), "2 steps are allowed");
        again();
        other[0][8] += 2u << 16;
        check(!compare(&c, other) && logged("too low"), "ours 1 below Linux's");
        again();
        other[0][8] += 1u << 16;
        check(compare(&c, other), "equal is allowed");
        again();
        other[1][15] -= 1u << 16;
        check(!compare(&c, other) && logged("A78 row 15"), "A78 row 15 is not like row 14");
    }
    g_case = "compare, clock";
    for (unsigned d = 0; d < 4; ++d)
        for (unsigned i = 0; i < 16; ++i) {
            Rows other;
            std::copy(&rows[0][0], &rows[0][0] + 64, &other[0][0]);
            other[d][i] += 1;
            check(!compare(&c, other) &&
                      logged("has a clock of " + std::to_string((kTable[d][i] & 0xFFFF) + 1)),
                  "named");
        }
    g_case = "compare, setting";
    for (unsigned off : {0xC00u, 0xC04u, 0xC08u, 0xC10u, 0xC14u, 0xC1Cu, 0xC20u, 0xC28u, 0xC2Cu, 0xC34u,
                         0xC3Cu, 0xC64u, 0xC88u}) {
        Chip o = c;
        o.bank[0].reg[(off - 0xC00) / 4] ^= 0x00020000;
        char name[16];
        snprintf(name, sizeof name, "0x%x is 0x", off);
        check(!compare(&o, rows) && logged(name), std::string("named ") + name);
    }
    {
        Chip o = c;
        o.choice = 0x0FFF0105;
        check(!compare(&o, rows) && logged("detector 5"), "a detector that does not exist");
        o = c;
        o.bank[0].reg[0] ^= 0x1111, o.bank[0].reg[1] ^= 0x1100, o.bank[0].reg[2] ^= 0x1111;
        check(compare(&o, rows), "bits from fuses are not compared");
        check(!logged("b938") && !logged("a829") && !logged("1017"), "and not printed");
        o.bank[0].reg[0] |= 0x10000;
        check(!compare(&o, rows) && !logged("0x1a829") && logged("0xc00 is 0x10000,"),
              "masked in the text too");
        o = c;
        o.bank[0].mode = 5;
        check(compare(&o, rows) && logged("0xc38 is 0x5"), "mode in the log");
    }
    g_case = "compare, answer";
    for (int by : {1, 2, 4, 9, -1}) {
        for (int slow_end = 0; slow_end < 2; ++slow_end) {
            Said s = e;
            uint8_t &x = slow_end ? s.of[1].slow : s.of[1].fast;
            x = uint8_t(x + by);
            Chip o;
            leave_question(o, one, s);
            check(!compare(&o, rows) && logged("does not fit"), "other answer");
        }
    }
    g_case = "compare, no answer to be had";
    {
        Chip o = c;
        o.bank[0].reg[0x18 / 4] = 0xA3C7;
        check(compare(&o, rows) && logged("0xa3c7") && logged("0 steps added by Linux are assumed"),
              "other clocks");
        o = c;
        o.bank[0].reg[0x6C / 4] = 0x5A5A0000;
        check(compare(&o, rows) && logged("no answer any more") && logged("are assumed"), "answer gone");
        for (int t : {0, 3, 8}) {
            Rows r;
            linux_table(e, t, true, r);
            check(compare(nullptr, r) && logged("cannot be read") && logged("are assumed"), "no block");
        }
    }
    g_case = "compare, shape";
    {
        Rows other;
        std::copy(&rows[0][0], &rows[0][0] + 64, &other[0][0]);
        other[2][15] = 87u << 16 | 659;
        check(!compare(&c, other) && logged("lowest"), "below 88");
        std::copy(&rows[0][0], &rows[0][0] + 64, &other[0][0]);
        other[1][0] = 169u << 16 | 2600;
        check(!compare(&c, other) && logged("highest"), "above the maker's although t is 0");
        for (unsigned junk : {0u, 0xFFFFu}) {
            for (unsigned i = 0; i < 64; ++i)
                (&other[0][0])[i] = junk << 16 | (kTable[i / 16][i % 16] & 0xFFFF);
            check(!compare(&c, other), "nonsense");
        }
    }
    /* Limits: each hides something of the block's value, and none may be called a contradiction. */
    g_case = "compare, random answers";
    std::mt19937 rng(77);
    unsigned upper = 0, several = 0;
    for (unsigned n = 0; n < 60000; ++n) {
        Said s = {};
        for (const Row &q : kRows) {
            const int mf = kStock.steps[q.det][q.first] - 64, ms = kStock.steps[q.det][q.last] - 64;
            const int f = mf + 8 - int(rng() % 40), w = std::min(f, ms + 8 - int(rng() % 40));
            s.of[q.word] = {uint8_t(f), uint8_t(std::max(1, w))};
        }
        const int t = n % 3 == 0 ? 0 : n % 3 == 1 ? 3 : 8;
        linux_table(s, t, rng() % 2, rows);
        Chip o;
        const Row &q = kRows[rng() % 9];
        leave_question(o, q, s);
        const bool good = compare(rng() % 8 ? &o : nullptr, rows);
        check(good, "false alarm, t " + std::to_string(t) + "\n" + g_log);
        upper += logged("upper limit"), several += logged("not only");
        check(logged("are assumed") || logged("not only") || logged("fits with " + std::to_string(t) + " "),
              "right t");
    }
    check(upper > 100 && several > 100, "the limits occur");
}

int main() {
    test_asking();
    test_calculating();
    test_comparing();
    printf("%u checks, %u failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}

// SPDX-License-Identifier: MIT
/* A model of the MT6893's radio subsystem for host tests: what it does with register accesses, DMA and commands, and
 * which accesses the real one would not survive. Violations are counted in `bad` and printed.
 *
 * Hardware facts: sources in drivers/experimental/mt6635/mt6893_connsys.hpp and mt6893_wifi_frames.hpp. */
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "mt6893_connsys_regs.hpp"
#include "mt6893_wifi_frames.hpp"

namespace model {
using namespace malum::mt6893_connsys;
using Buffer = std::vector<uint8_t>;

constexpr uint32_t kWhole = 1u << 30; /* a descriptor's last segment */
inline void put32(Buffer &b, size_t at, uint32_t v) {
    if (b.size() < at + 4) b.resize(at + 4);
    std::memcpy(&b[at], &v, 4);
}

struct Chip {
    /* What a test may set. */
    unsigned lost_owns = 0; /* requests for the chip that get no answer */
    bool on = true, firmware = true, wakes = true, gives_own = true, own_needs_wake = false, dma_stops = true, writable = true;
    bool answers = true, ends_scan = true, crashes = false, fetches = true;
    unsigned own_delay_ms = 3;
    std::deque<Buffer> left_over;          /* events that Linux has not fetched */
    std::vector<Buffer> on_air;            /* frames that a scan finds */
    Buffer capability;
    uint8_t station[6] = {}; /* the last address that we gave ourselves */
    /* What a test may look at. */
    unsigned bad = 0, dropped = 0, data_parts = 0;
    unsigned channel_lists = 0, power_tables = 0;
    std::vector<Buffer> commands;
    std::string text;
    uint64_t now = 1000;

    std::map<uint32_t, uint32_t> regs;
    std::vector<uint8_t> memory = std::vector<uint8_t>(kDmaMemoryBytes, 0xEE);
    struct Store {
        uint32_t at, value;
    };
    std::vector<Store> stores; /* written by the CPU, not yet visible to the chip */
    std::map<uint32_t, uint32_t> tx_chip, rx_chip; /* the chip's index, by ring register address */
    std::deque<Buffer> events, data;
    uint64_t own_at = 0, scan_ends = 0;
    uint8_t scan_sequence = 0;
    bool scanning = false, active = false, stale_cache = true;

    Chip() {
        regs[kRailMode] = 1;
        regs[kPowerStatus] = 2;
        regs[kHostClock] = 1;
        regs[kWifiReady] = 3;
        regs[kWifiOwn] = 4; /* the firmware has it, and sleeps */
        regs[kSleepStatus] = 0x20;
        regs[kInfraId] = kInfraIdValue;
        regs[kRingsAlive] = 2;
        for (uint32_t dma : kDmaEngines) {
            regs[dma + kDmaControl] = 0x5820D075 | kTxBusy;
            regs[dma + kDmaInterruptEnable] = 0xF;
        }
        /* Linux's rings: indices in the middle, elsewhere in the range. */
        for (uint32_t n : {0u, 2u, 4u, 16u, 17u}) ring(kDma1 + kDmaTxRing + n * 16, 77, tx_chip);
        for (uint32_t n = 0; n < 4; ++n) ring(kDma0 + kDmaRxRing + n * 16, 12, rx_chip);
        ring(kDma1 + kDmaRxRing, 9, rx_chip);
    }
    void ring(uint32_t at, uint32_t index, std::map<uint32_t, uint32_t> &chip) {
        regs[at] = kDmaMemory + 0xA00000;
        regs[at + 4] = 256;
        regs[at + 8] = index;
        chip[at] = index;
    }

    void wrong(const char *what, uint32_t at) {
        ++bad;
        std::fprintf(stderr, "MODEL: %s at %#x\n", what, at);
    }
    bool owned() { return (regs[kWifiOwn] & 4) == 0; }
    virtual bool asleep() { return regs[kSleepStatus] & 0x20; }
    static bool engine(uint32_t at) { return (at >= kDma0 && at < 0x18028000) || (at >= 0x18402000 && at < 0x18410000); }
    bool allowed(uint32_t at) {
        if (at < 0x18000000 || at > 0x18FFFFFF) return true;
        if (!on) return wrong("access while off", at), false;
        if (at >= 0x18060000 && at < 0x18070000) return true;
        if (asleep()) return wrong("access while asleep", at), false;
        if (engine(at) && !owned()) return wrong("access without ownership", at), false;
        return true;
    }

    uint32_t rd(uint32_t at) {
        if (!allowed(at)) return kDeadRead;
        step();
        if (at == kWifiOwn && own_at && now >= own_at) regs[kWifiOwn] = 0, own_at = 0;
        if (at == kDma0 + kDmaControl || at == kDma1 + kDmaControl) {
            uint32_t &c = regs[at];
            const uint32_t seen = c;
            if (!(c & kTxOn) && dma_stops) c &= ~kTxBusy; /* a moment after the stop */
            if (!(c & kRxOn) && dma_stops) c &= ~kRxBusy;
            return seen;
        }
        if (const auto it = tx_chip.find(at - 12); it != tx_chip.end()) return it->second;
        if (const auto it = rx_chip.find(at - 12); it != rx_chip.end()) return it->second;
        return regs[at];
    }
    void wr(uint32_t at, uint32_t value) {
        if (!allowed(at)) return;
        if (at < 0x18000000) return wrong("write to a shared block", at);
        if (at == kWifiOwn) {
            if (value == 2 && lost_owns) return static_cast<void>(--lost_owns);
            if (value == 2 && gives_own && !(own_needs_wake && !(regs[kWakeWifi] & 1))) own_at = now + own_delay_ms * 1000;
            return;
        }
        if (at == kWakeWifi) {
            regs[at] = value;
            if (value & 1 && wakes) regs[kSleepStatus] &= ~0x20u;
            if (!(value & 1)) regs[kSleepStatus] |= 0x20u;
            return;
        }
        for (uint32_t dma : kDmaEngines) {
            if (at == dma + kDmaResetTx)
                for (auto &[r, index] : tx_chip)
                    if ((r & ~0xFFFu) == dma) index = 0;
            if (at == dma + kDmaResetRx)
                for (auto &[r, index] : rx_chip)
                    if ((r & ~0xFFFu) == dma) index = 0;
            const bool running = regs[dma + kDmaControl] & (kTxOn | kRxOn | kTxBusy | kRxBusy);
            if (running && at >= dma + 0x300 && at < dma + 0x700 && ((at & 0xF) != 8 || at >= dma + 0x600))
                wrong("ring moved while the DMA runs", at);
        }
        regs[at] = value;
        step();
    }

    void us(uint32_t n) { now += n, step(); }
    void ms(uint32_t n) { us(n * 1000); }
    uint64_t now_us() { return now += 1; }

    /* Memory: the CPU's writes wait in a buffer until a barrier. */
    void barrier() {
        for (const Store &s : stores) std::memcpy(&memory[s.at - kDmaMemory], &s.value, 4);
        stores.clear();
    }
    bool inside(uint32_t at, uint32_t bytes) {
        return at >= kDmaMemory && at % 4 == 0 && bytes <= kDmaMemoryBytes && at - kDmaMemory <= kDmaMemoryBytes - bytes;
    }
    void to_memory(uint32_t at, const void *from, uint32_t bytes) {
        if (!inside(at, bytes)) return wrong("CPU write outside the DMA memory", at);
        for (uint32_t i = 0; i < bytes; i += 4) {
            uint32_t v = 0;
            std::memcpy(&v, static_cast<const uint8_t *>(from) + i, bytes - i < 4 ? bytes - i : 4);
            if (writable) stores.push_back({at + i, v});
        }
    }
    void from_memory(void *to, uint32_t at, uint32_t bytes) {
        if (!inside(at, bytes)) return wrong("CPU read outside the DMA memory", at);
        if (!stores.empty()) { /* a CPU sees its own writes */
            Buffer now_seen(memory.begin() + (at - kDmaMemory), memory.begin() + (at - kDmaMemory) + ((bytes + 3) & ~3u));
            for (const Store &s : stores)
                if (s.at >= at && s.at < at + bytes) std::memcpy(&now_seen[s.at - at], &s.value, 4);
            std::memcpy(to, now_seen.data(), bytes);
            return;
        }
        std::memcpy(to, &memory[at - kDmaMemory], bytes);
    }
    void discard_cache(uint32_t at, uint32_t bytes) {
        if (at == kDmaMemory && bytes == kDmaMemoryBytes) stale_cache = false;
    }
    template <class... A> void log(const char *format, A... a) {
        char line[512];
        if constexpr (sizeof...(a) == 0)
            std::snprintf(line, sizeof(line), "%s", format);
        else
            std::snprintf(line, sizeof(line), format, a...);
        text += line;
    }

    /* The chip's side. */
    uint32_t load(uint32_t at) {
        uint32_t v = 0;
        if (!inside(at, 4)) return wrong("DMA outside its memory", at), 0;
        std::memcpy(&v, &memory[at - kDmaMemory], 4);
        return v;
    }
    virtual void on_time() {}
    void step() {
        on_time();
        if (scanning && now >= scan_ends) {
            scanning = false;
            if (crashes) events.push_back(event(0xF0, 0, Buffer(16, 'x')));
            else if (ends_scan) events.push_back(event(0x0D, 0, Buffer{scan_sequence, 0, 0, 0}));
        }
        if (regs[kDma1 + kDmaControl] & kTxOn)
            for (auto &[at, index] : tx_chip) fetch(at, index);
        if (regs[kDma1 + kDmaControl] & kRxOn) {
            while (!left_over.empty() && store(kDma1 + kDmaRxRing, left_over.front())) left_over.pop_front();
            while (!events.empty() && store(kDma1 + kDmaRxRing, events.front())) events.pop_front();
        }
        if (regs[kDma0 + kDmaControl] & kRxOn)
            while (!data.empty() && store(kDma0 + kDmaRxRing, data.front())) data.pop_front();
        if (regs[kDma0 + kDmaControl] & kRxOn)
            while (!done.empty() && store(kDma0 + kDmaRxRing + 2 * 16, done.front())) done.pop_front();
    }
    void fetch(uint32_t at, uint32_t &index) {
        while (fetches && index != regs[at + 8]) {
            if (at == kDma1 + kDmaTxRing) {
                data_frame(at, index);
                continue;
            }
            if (at != kDma1 + kDmaTxRing + 17 * 16) return wrong("something sent on another ring", at), void(index = regs[at + 8]);
            const uint32_t d = regs[at] + index * 16, buffer = load(d), control = load(d + 4);
            const uint32_t bytes = control >> 16 & 0x3FFF;
            if (control >> 31 || !(control & kWhole) || !bytes || bytes > 1600 || !inside(buffer, bytes))
                return wrong("bad send descriptor", d), void(index = regs[at + 8]);
            Buffer c(memory.begin() + (buffer - kDmaMemory), memory.begin() + (buffer - kDmaMemory) + bytes);
            const uint32_t done = control | 1u << 31;
            std::memcpy(&memory[d + 4 - kDmaMemory], &done, 4);
            index = (index + 1) % regs[at + 4];
            commands.push_back(c);
            command(c);
        }
    }
    /* Data frames: descriptor and appendix come through the ring, the frame when it is sent. */
    struct Sending {
        uint16_t token;
        Buffer head;
        uint32_t address, bytes;
    };
    std::deque<Sending> sending;
    std::vector<std::pair<Buffer, Buffer>> sent; /* head, Ethernet frame as it was when it left */
    bool returns_tokens = true;
    unsigned report_version = 2;
    void data_frame(uint32_t at, uint32_t &index) {
        const uint32_t d = regs[at] + index * 16, buffer = load(d), control = load(d + 4);
        if (control >> 31 || !(control & kWhole) || (control >> 16 & 0x3FFF) != 64 || !inside(buffer, 64))
            return wrong("bad data descriptor", d), void(index = regs[at + 8]);
        Buffer head(memory.begin() + (buffer - kDmaMemory), memory.begin() + (buffer - kDmaMemory) + 64);
        const uint32_t address = load(buffer + 40), length = load(buffer + 44), token = load(buffer + 32);
        const uint32_t bytes = length & 0xFFF, whole = load(buffer) & 0xFFFF;
        if ((token >> 15) != 1 || !(length & 0x8000) || length >> 16 || whole != bytes + 32 || !inside(address, bytes))
            wrong("bad appendix", buffer);
        for (const Sending &s : sending)
            if (s.token == (token & 0x7FFF)) wrong("token used twice", buffer);
        sending.push_back({static_cast<uint16_t>(token & 0x7FFF), head, address, bytes});
        const uint32_t done = control | 1u << 31;
        std::memcpy(&memory[d + 4 - kDmaMemory], &done, 4);
        index = (index + 1) % regs[at + 4];
    }
    /* Sends up to n frames that wait and returns their tokens in one report, which counts to 127. */
    void transmit(unsigned n) {
        Buffer report(8);
        unsigned count = 0;
        for (; count < n && count < 127 && !sending.empty(); ++count) {
            const Sending s = sending.front();
            sending.pop_front();
            sent.push_back({s.head, Buffer(memory.begin() + (s.address - kDmaMemory), memory.begin() + (s.address - kDmaMemory) + s.bytes)});
            if (report_version == 3) {
                put32(report, report.size(), 1u << 31 | 123);
                put32(report, report.size(), static_cast<uint32_t>(s.token) << 16 | 5);
            } else {
                put32(report, report.size(), s.token | 5u << 15 | 1u << 25);
            }
        }
        if (!count || !returns_tokens) return;
        put32(report, 0, static_cast<uint32_t>(report.size()) | count << 16 | 6u << 27);
        put32(report, 4, report_version << 16);
        done.push_back(report);
    }
    std::deque<Buffer> done;

    bool store(uint32_t at, const Buffer &b) {
        uint32_t &index = rx_chip[at];
        if (index == regs[at + 8]) return false; /* full: the last entry is never used */
        if (stale_cache) wrong("DMA into memory with stale cache lines", at);
        const uint32_t d = regs[at] + index * 16, buffer = load(d), control = load(d + 4), room = control >> 16 & 0x3FFF;
        if (control >> 31 || b.size() > room || !inside(buffer, room)) return wrong("bad receive descriptor", d), true;
        std::memcpy(&memory[buffer - kDmaMemory], b.data(), b.size());
        const uint32_t done = static_cast<uint32_t>(b.size()) << 16 | kWhole | 1u << 31;
        std::memcpy(&memory[d + 4 - kDmaMemory], &done, 4);
        index = (index + 1) % regs[at + 4];
        return true;
    }

    static Buffer event(uint8_t id, uint8_t sequence, const Buffer &payload) {
        Buffer b(36);
        b[28] = id;
        b[29] = sequence;
        b.insert(b.end(), payload.begin(), payload.end());
        put32(b, 0, static_cast<uint32_t>(b.size()) | 7u << 27);
        put32(b, 24, static_cast<uint32_t>(b.size() - 24) | 0xE000u << 16);
        return b;
    }
    /* A received 802.11 frame with groups 4 and 3 and two filler bytes in front. */
    static Buffer air(uint8_t channel, uint8_t strength, const Buffer &frame, uint32_t type = 2) {
        Buffer b(24 + 16 + 8 + 2);
        b.insert(b.end(), frame.begin(), frame.end());
        put32(b, 0, static_cast<uint32_t>(b.size() - 0) | type << 27 | (type == 7 ? 1u << 16 : 0));
        put32(b, 4, 1u << 14 | 1u << 13);
        put32(b, 8, 1u << 14 | 24u / 2 << 8);
        put32(b, 12, static_cast<uint32_t>(channel) << 8);
        put32(b, 24 + 16 + 4, strength | 0xFFFFFF00u);
        return b;
    }
    static Buffer beacon(const uint8_t (&bssid)[6], uint8_t channel) {
        Buffer b(36);
        b[0] = 0x80;
        std::memset(&b[4], 0xFF, 6);
        std::memcpy(&b[10], bssid, 6);
        std::memcpy(&b[16], bssid, 6);
        for (uint8_t v : Buffer{0, 4, 'S', 'E', 'C', 'R', 3, 1, channel}) b.push_back(v);
        return b;
    }
    /* As seen on the device: no chip, firmware or address. */
    static Buffer default_capability(bool with_address = false) {
        Buffer b(4);
        b[0] = with_address ? 7 : 4;
        const auto add = [&](uint32_t tag, const Buffer &v) {
            put32(b, b.size(), tag);
            put32(b, b.size(), static_cast<uint32_t>(v.size()));
            b.insert(b.end(), v.begin(), v.end());
        };
        if (with_address) {
            add(5, {0x93, 0x68, 1, 0, 0, 0, 0, 0});
            add(6, {1, 2, 3, 4, 'a', 'b', 'c', 'd'});
        }
        add(0x99, {1, 2, 3, 4});
        if (with_address) add(7, {0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0, 0});
        add(9, {0, 0, 32, 0});
        add(20, {0x35, 0x66, 0, 0});
        add(8, {1, 1, 1, 3, 2, 1, 1, 1, 1, 1, 0xF, 1});
        return b;
    }

    /* Both times that the request has: longer than from one beacon to the next. */
    static bool listens_long(const uint8_t *p) { return p[154] + p[155] * 256 > 103 && p[828] + p[829] * 256 > 103; }

    virtual ~Chip() = default;
    virtual void command(const Buffer &c) {
        uint32_t word0, word1;
        std::memcpy(&word0, &c[0], 4);
        std::memcpy(&word1, &c[4], 4);
        if (c.size() < 64 || (word0 & 0xFFFF) != c.size() || (word0 >> 23 & 3) != 2 || (word1 >> 16 & 3) != 1 ||
            c[32] + c[33] * 256u != c.size() - 32 || c[37] != 0xA0 || c[39] == 0)
            return wrong("bad command header", c[36]);
        if (!answers) return;
        const uint8_t *p = &c[0] + 64;
        const size_t n = c.size() - 64;
        switch (c[36]) {
        case 0x8A:
            events.push_back(event(0xEC, static_cast<uint8_t>(c[39] + 1), capability)); /* somebody else's */
            events.push_back(event(0xEC, c[39], capability));
            break;
        case 0x11:
            if (n != 12 || p[0] || p[1] > 1) wrong("bad BSS command", 0x11);
            if (!malum::mt6893_wifi::station_address(p + 4)) wrong("no station address", 0x11);
            std::memcpy(station, p + 4, 6);
            active = p[1] != 0;
            break;
        case 0x03: {
            if (n != 1188 || p[2] != 0 || p[3] != 0 || p[4] || p[5] || p[158] != 4 || !active) wrong("not a passive scan", 3);
            if (!listens_long(p)) wrong("listens too short", 3);
            scan_sequence = p[0];
            scanning = true;
            scan_ends = now + 4000000;
            for (const Buffer &f : on_air) data.push_back(f);
            break;
        }
        case 0x1B: scanning = false; break;
        case 0x48: ++data_parts; if (n != 1500) wrong("device data", 0x48); break;
        case 0x02: if (n != 12) wrong("basic config", 2); break;
        case 0x0F:
            if (n != 56 || p[2] != (channel_lists++ & 1 ? 0 : 1) || p[0] == 0) wrong("channel list", 0x0F);
            break;
        case 0x49:
            if (n != 1472 || p[3] != 61 || (p[4] ? p[6] != 8 : p[6] != 1)) wrong("power limits", 0x49);
            ++power_tables;
            break;
        case 0x0A: if (n != 68 || p[0] != 0x0B) wrong("receive filter", 0x0A); break;
        case 0x21: if (n != 4 || p[1]) wrong("power save", 0x21); break;
        default: wrong("unknown command", c[36]);
        }
    }
};
} // namespace model

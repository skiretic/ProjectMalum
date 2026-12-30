// SPDX-License-Identifier: MIT
#pragma once
/* A UFS host controller with a device behind it, for the host tests. It has its own reading of the registers and
 * descriptors and does not use the driver's headers, so that both cannot share a mistake. Every write that reaches the
 * device is held against `may_first` and `may_last`, which only the test sets.
 *
 * Hardware facts: sources in drivers/experimental/mt6893/ufs_proto.hpp. */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace ufsmodel {

constexpr uint32_t kBlock = 4096;

enum class Fault {
    None,
    Drop,            /* the device never answers */
    ControllerError, /* the controller reports a failed transfer */
    Busy,
    Attention,
    DeviceReset, /* the device lost its cache and says so */
    Medium,      /* a hard error */
    Fatal,       /* the controller stops with a fatal error */
    LinkLost,
    PaInit, /* the data link layer asks for a reset */
    ShortTransfer,
    WrongTag,
};

struct Lun {
    uint64_t blocks = 0;
    uint8_t enable = 0, boot = 0, protect = 0, shift = 12, type = 0;
    std::map<uint64_t, std::vector<uint8_t>> stable, cache; /* what survives a power cut, and what may not */
};

struct Model {
    /* memory */
    uint64_t ram_base = 0x1C0000000ULL;
    static constexpr uint64_t kRamBytes = 16u << 20;
    std::unique_ptr<uint8_t, void (*)(void *)> ram{static_cast<uint8_t *>(std::calloc(kRamBytes, 1)),
                                                   std::free};
    uint8_t *at(uint64_t pa, uint64_t len) {
        if (pa < ram_base || pa - ram_base > kRamBytes || len > kRamBytes - (pa - ram_base)) {
            std::fprintf(stderr, "DMA outside RAM: %llx+%llx\n", (unsigned long long)pa,
                         (unsigned long long)len);
            std::abort();
        }
        return ram.get() + (pa - ram_base);
    }
    uint32_t le(uint64_t pa) {
        uint32_t v;
        std::memcpy(&v, at(pa, 4), 4);
        return v;
    }
    void le(uint64_t pa, uint32_t v) { std::memcpy(at(pa, 4), &v, 4); }
    std::function<void(uint64_t pa, void *data, uint32_t len, bool to_device)>
        dma; /* sees caches, in the driver test */
    void copy(uint64_t pa, void *data, uint32_t len, bool to_device) {
        (void)at(pa, len);
        if (dma) return dma(pa, data, len, to_device);
        if (to_device)
            std::memcpy(data, at(pa, len), len);
        else
            std::memcpy(at(pa, len), data, len);
    }

    /* registers */
    uint32_t cap = (1u << 24) | (7u << 16) | 31u;
    uint32_t is = 0, ie = 0, hce = 0, doorbell = 0, tasks_doorbell = 0, run = 0, task_run = 0,
             aggregation = 0, ahit = 0;
    uint64_t list = 0, task_list = 0;
    uint32_t uic1 = 0, uic2 = 0, uic3 = 0, uec_dl = 0, uec_pa = 0;
    bool link = false, init_flag = false, initialised = false, hce_stuck = false, no_link = false,
         no_nop = false, tasks_work = true, list_stuck = false, doorbell_stuck = false;
    uint32_t init_polls = 3;
    uint64_t now = 1;
    uint32_t starts = 0, commands = 0, writes = 0, flushes = 0, aborts = 0, max_depth = 0, latency = 3;
    /* The link's attributes, only for a controller of which the driver sets some (MediaTek's). */
    bool lost = false, attributes = false,
         deaf = false; /* deaf: the link runs at a gear that does not work */
    std::map<uint32_t, uint32_t> attr;
    uint32_t mode_status = 0, good_gear = 4, agreed_gear = 4, version = 5, bad_links = 0, gear_changes = 0;
    void default_attributes() {
        attr = {{0xD0A8, 1}, {0x155E, 1}, {0xD0A6, 0x40},    {0xD0A1, 0x20}, {0x1561, 2},
                {0x1581, 2}, {0x1587, 4}, {0x15A9, version}, {0x1568, 1},    {0x1583, 1},
                {0x1560, 1}, {0x1580, 1}, {0x156A, 1},       {0x1571, 0x55}};
        mode_status = 0;
        deaf = false;
    }
    std::deque<std::pair<uint32_t, uint32_t>> queue; /* tag, steps until it is done */

    /* device */
    Lun lun[8];
    bool ua_pending = false;
    uint64_t may_first = 1, may_last = 0; /* the test's own idea of the window: empty */
    uint32_t may_lun = 2;
    uint32_t stray = 0, bad = 0; /* writes outside, and anything that the driver should never send */
    std::string complaint;
    std::function<Fault(const uint8_t *upiu)> fault;
    std::function<bool(uint64_t lba)>
        tear; /* false: this block of a write is not stored, the request then hangs */

    Model() {
        for (int i : {0, 1})
            lun[i] = {1024, 1, static_cast<uint8_t>(i + 1), 0, 12, 0, {}, {}};
        lun[2] = {131072, 2, 0, 0, 12, 0, {}, {}};
    }
    void complain(const std::string &s) {
        ++bad;
        if (complaint.empty()) complaint = s;
    }

    void read_block(Lun &l, uint64_t lba, uint8_t *out) {
        for (auto *m : {&l.cache, &l.stable})
            if (auto it = m->find(lba); it != m->end())
                return void(std::memcpy(out, it->second.data(), kBlock));
        for (uint32_t i = 0; i < kBlock; i += 8) { /* untouched blocks tell where they are */
            const uint64_t v = (lba << 16) ^ (i * 0x9E3779B97F4A7C15ULL);
            std::memcpy(out + i, &v, 8);
        }
    }
    void lose_cache() {
        for (auto &l : lun)
            l.cache.clear();
    }
    void flush(Lun &l) {
        for (auto &[lba, data] : l.cache)
            l.stable[lba] = std::move(data);
        l.cache.clear();
    }
    /* A device that was started by somebody else, with the link up. */
    void running() {
        hce = 1;
        link = initialised = true;
        run = task_run = 1;
    }

    uint32_t hcs() const { return (link ? 1u : 0u) | (hce ? 0xEu : 0u) | mode_status << 8; }
    bool irq() const { return (is & ie) != 0; }

    uint32_t rd(uint32_t off) {
        ++now;
        step();
        switch (off) {
        case 0x00:
            return cap;
        case 0x08:
            return 0x300;
        case 0x18:
            return ahit;
        case 0x20:
            return is;
        case 0x24:
            return ie;
        case 0x30:
            return hcs();
        case 0x34:
            return hce;
        case 0x38: {
            const uint32_t v = uec_pa;
            uec_pa = 0;
            return v;
        }
        case 0x3C: {
            const uint32_t v = uec_dl;
            uec_dl = 0;
            return v;
        }
        case 0x40:
        case 0x44:
        case 0x48:
            return 0;
        case 0x4C:
            return aggregation;
        case 0x50:
            return static_cast<uint32_t>(list);
        case 0x54:
            return static_cast<uint32_t>(list >> 32);
        case 0x58:
            return doorbell;
        case 0x60:
            return run;
        case 0x70:
            return static_cast<uint32_t>(task_list);
        case 0x74:
            return static_cast<uint32_t>(task_list >> 32);
        case 0x78:
            return tasks_doorbell;
        case 0x80:
            return task_run;
        case 0x94:
            return uic1;
        case 0x98:
            return uic2;
        case 0x9C:
            return uic3;
        }
        complain("read of register " + std::to_string(off));
        return 0;
    }

    void wr(uint32_t off, uint32_t v) {
        ++now;
        const auto base = [&](uint64_t &r, bool high) {
            if (doorbell || tasks_doorbell || (&r == &list ? run : task_run))
                complain("list moved while it runs");
            if (list_stuck) return;
            r = high ? (r & 0xFFFFFFFFu) | (uint64_t{v} << 32) : (r & ~0xFFFFFFFFULL) | (v & ~1023u);
        };
        switch (off) {
        case 0x18:
            ahit = v;
            if (v) complain("auto-hibernate");
            return;
        case 0x20:
            is &= ~v;
            return;
        case 0x24:
            ie = v;
            return;
        case 0x34:
            if (!(v & 1u)) {
                if (hce_stuck) return;
                hce = 0;
                link = initialised = false;
                is = ie = doorbell = tasks_doorbell = run = task_run = 0;
                queue.clear();
            } else if (!hce) {
                hce = 1;
                ++starts;
                default_attributes();
                lost = false;
            }
            return;
        case 0x4C:
            aggregation = v;
            return;
        case 0x50:
            return base(list, false);
        case 0x54:
            return base(list, true);
        case 0x58:
            if (!run || !(link || lost) || !hce) complain("doorbell without a running list");
            if (doorbell & v) complain("doorbell of a busy slot");
            doorbell |= v;
            for (uint32_t t = 0; t < 32; ++t)
                if (v >> t & 1u) queue.emplace_back(t, latency);
            max_depth = std::max<uint32_t>(max_depth, static_cast<uint32_t>(__builtin_popcount(doorbell)));
            return;
        case 0x5C:
            if (!doorbell_stuck) doorbell &= v;
            for (auto it = queue.begin(); it != queue.end();)
                it = (v >> it->first & 1u) ? it + 1 : queue.erase(it);
            return;
        case 0x60:
            run = v & 1u;
            return;
        case 0x70:
            return base(task_list, false);
        case 0x74:
            return base(task_list, true);
        case 0x78:
            task();
            return;
        case 0x7C:
            tasks_doorbell &= v;
            return;
        case 0x80:
            task_run = v & 1u;
            return;
        case 0x90:
            uic(v);
            return;
        case 0x94:
            uic1 = v;
            return;
        case 0x98:
            uic2 = v;
            return;
        case 0x9C:
            uic3 = v;
            return;
        }
        complain("write of register " + std::to_string(off));
    }

    void uic(uint32_t cmd) {
        is |= 1u << 10;
        uic2 = 0;
        if (cmd == 0x16) {
            const bool set =
                !attributes || (attr[0xD0A8] == 0 && attr[0x155E] == 0 && !(attr[0xD0A6] & 0x40));
            if (!set) complain("link startup before the attributes are set");
            if (no_link || !set || (bad_links && bad_links--))
                uic2 = 1;
            else
                link = true;
        } else if (cmd == 0x01) {
            uic3 = attributes ? (attr.count(uic1 >> 16) ? attr[uic1 >> 16] : 0) : uic1 >> 16;
        } else if (cmd == 0x03 && attributes && uic1 == 0x15870000u && link) {
            uic3 = 4;
        } else if (cmd == 0x02 && attributes && !(uic1 & 0xFFFFu)) {
            attr[uic1 >> 16] = uic3;
            if (uic1 >> 16 == 0x1571) change_mode();
        } else {
            complain("UIC command " + std::to_string(cmd));
        }
    }

    /* JESD220 and UniPro: gear, lanes, termination and series at both sides, then the mode. */
    void change_mode() {
        ++gear_changes;
        const uint32_t gear = attr[0x1583];
        bool ok = link && attr[0x1571] == 0x11 && gear >= 1 && gear <= 4 && attr[0x1568] == gear &&
                  attr[0x1580] == 2 && attr[0x1560] == 2 && attr[0x1584] == 1 && attr[0x1569] == 1 &&
                  attr[0x156A] == 2 && attr[0x15D4] == (gear == 4 && version >= 5 ? 1u : 3u);
        const uint32_t timeouts[] = {8191, 65535, 32767};
        for (uint32_t i = 0; i < 6; ++i)
            ok = ok && attr[0x15B0 + i] == timeouts[i % 3];
        for (uint32_t i = 0; i < 3; ++i)
            ok = ok && attr[0xD041 + i] == timeouts[i];
        if (!ok) complain("gear change with wrong settings");
        const bool agreed = gear <= agreed_gear; /* else the other side refuses, and the link stays slow */
        mode_status = ok && agreed ? 1 : 4;
        deaf = agreed && gear > good_gear;
        is |= 1u << 4;
    }

    void task() {
        tasks_doorbell |= 1u;
        const uint64_t e = task_list;
        const uint8_t *u = at(e + 16, 32);
        if (u[0] != 0x04 || (u[5] != 0x01 && u[5] != 0x80)) complain("task function");
        if (!tasks_work) return;
        ++aborts;
        const uint32_t tag = u[19];
        for (auto it = queue.begin(); it != queue.end();)
            it = it->first == tag ? queue.erase(it) : it + 1;
        uint8_t r[32] = {0x24, 0, u[2], u[3]};
        std::memcpy(at(e + 48, 32), r, 32);
        le(e + 8, 0);
        tasks_doorbell = 0;
        is |= 1u << 9;
    }

    void step() {
        if (queue.empty()) return;
        for (auto &q : queue)
            if (q.second) --q.second;
        for (auto it = queue.begin(); it != queue.end(); ++it)
            if (it->second == 0) {
                const uint32_t tag = it->first;
                queue.erase(it);
                execute(tag);
                return;
            }
    }

    static uint32_t be(const uint8_t *p, int n) {
        uint32_t v = 0;
        while (n--)
            v = v << 8 | *p++;
        return v;
    }

    void execute(uint32_t tag) {
        const uint64_t e = list + tag * 32u;
        const uint64_t d = le(e + 16) | (uint64_t{le(e + 20)} << 32);
        if ((d & 127u) || (le(e) >> 28) != 1u || (le(e) & 0x00FFFFFFu)) complain("transfer entry");
        uint8_t u[32], r[512] = {};
        std::memcpy(u, at(d, 32), 32);
        const uint64_t answer = d + (le(e + 24) >> 16) * 4u;
        const uint32_t segments = le(e + 28) & 0xFFFFu;
        const uint64_t prdt = d + (le(e + 28) >> 16) * 4u;
        if (u[3] != tag) complain("tag");
        ++commands;
        const Fault f = fault ? fault(u) : Fault::None;
        r[2] = u[2];
        r[3] = u[3];
        const auto done = [&](uint32_t ocs) {
            std::memcpy(at(answer, 512), r, 512);
            le(e + 8, ocs);
            doorbell &= ~(1u << tag);
            is |= 1u;
        };
        const auto sense = [&](uint8_t key, uint8_t asc, uint8_t ascq) {
            r[7] = 2;
            r[33] = 18;
            r[34] = 0x70;
            r[36] = key;
            r[41] = 10;
            r[46] = asc;
            r[47] = ascq;
            done(0);
        };
        r[0] = u[0] | 0x20u;
        if (f == Fault::Drop || deaf) return;
        if (f == Fault::Fatal) {
            is |= 1u << 16;
            return;
        }
        if (f == Fault::LinkLost) {
            link = false;
            lost = true; /* the driver may not know yet */
            is |= 1u << 7;
            return;
        }
        if (f == Fault::PaInit) {
            uec_dl = (1u << 31) | (1u << 13);
            is |= 1u << 2;
            return;
        }
        if (f == Fault::WrongTag) {
            r[3] ^= 1u;
            return done(0);
        }
        if (f == Fault::ControllerError) return done(5);
        if (u[0] == 0x00) {
            if (no_nop) return;
            return done(0);
        }
        if (u[0] == 0x16) {
            query(u, r);
            return done(0);
        }
        if (u[0] != 0x01) {
            complain("transaction");
            return done(1);
        }
        r[0] = 0x21;
        if (!initialised) complain("SCSI command before fDeviceInit");
        if (u[2] >= 8) {
            complain("well-known unit");
            return done(0);
        }
        Lun &l = lun[u[2]];
        const uint8_t *c = u + 16;
        if (f == Fault::Busy) {
            r[7] = 8;
            return done(0);
        }
        if (f == Fault::DeviceReset) {
            lose_cache();
            return sense(6, 0x29, 0);
        }
        if (f == Fault::Attention) return sense(6, 0x2A, 1);
        if (f == Fault::Medium) return sense(3, 0x11, 0);
        if (ua_pending && c[0] != 0x12) {
            ua_pending = false;
            return sense(6, 0x29, 0);
        }
        const uint32_t expected = be(u + 12, 4);
        const auto each = [&](uint32_t bytes, auto fn) {
            uint32_t at_byte = 0;
            for (uint32_t s = 0; s < segments; ++s) {
                const uint64_t pa = le(prdt + s * 16u) | (uint64_t{le(prdt + s * 16u + 4u)} << 32);
                const uint32_t n = (le(prdt + s * 16u + 12u) & 0x3FFFFu) + 1u;
                if ((pa & 3u) || (n & 3u) || le(prdt + s * 16u + 8u)) complain("segment");
                fn(pa, at_byte, n);
                at_byte += n;
            }
            if (at_byte != bytes) complain("the segments hold another size");
        };
        const auto give = [&](std::vector<uint8_t> data) {
            if (!(u[1] & 0x40u) || (le(e) >> 25 & 3u) != 2u || expected != data.size())
                complain("read direction");
            each(expected, [&](uint64_t pa, uint32_t o, uint32_t n) { copy(pa, data.data() + o, n, false); });
        };
        switch (c[0]) {
        case 0x00:
            return done(0);
        case 0x12: {
            std::vector<uint8_t> v(36, ' ');
            const char text[] = "MODELUFSTEST DISK 0001  R001";
            v[0] = 0;
            v[1] = 0;
            v[2] = 6;
            v[3] = 2;
            v[4] = 31;
            v[5] = v[6] = v[7] = 0;
            std::memcpy(v.data() + 8, text, 28);
            give(v);
            return done(0);
        }
        case 0x25: {
            std::vector<uint8_t> v(8);
            const uint32_t last = static_cast<uint32_t>(l.blocks - 1);
            for (int i = 0; i < 4; ++i)
                v[i] = static_cast<uint8_t>(last >> (24 - 8 * i));
            v[6] = 0x10;
            give(v);
            return done(0);
        }
        case 0x35:
            ++flushes;
            flush(l);
            return done(0);
        case 0x28: {
            const uint64_t lba = be(c + 2, 4), n = be(c + 7, 2);
            if (n == 0 || lba + n > l.blocks) {
                complain("read range");
                return sense(5, 0x21, 0);
            }
            std::vector<uint8_t> v(n * kBlock);
            for (uint64_t i = 0; i < n; ++i)
                read_block(l, lba + i, v.data() + i * kBlock);
            give(v);
            if (f == Fault::ShortTransfer) {
                r[1] = 0x20;
                r[14] = 0x10;
            }
            return done(0);
        }
        case 0x2A: {
            ++writes;
            const uint64_t lba = be(c + 2, 4), n = be(c + 7, 2);
            if (u[2] != may_lun || n == 0 || lba < may_first || lba > may_last || lba + n - 1 > may_last)
                ++stray;
            if (!(u[1] & 0x20u) || (le(e) >> 25 & 3u) != 1u || expected != n * kBlock)
                complain("write direction");
            std::vector<uint8_t> v(n * kBlock);
            each(expected, [&](uint64_t pa, uint32_t o, uint32_t len) { copy(pa, v.data() + o, len, true); });
            bool torn = false;
            for (uint64_t i = 0; i < n; ++i) {
                if (tear && !tear(lba + i)) {
                    torn = true;
                    continue;
                }
                auto &to = (c[1] & 8u) ? l.stable : l.cache;
                if (c[1] & 8u) l.cache.erase(lba + i);
                to[lba + i].assign(v.begin() + static_cast<long>(i * kBlock),
                                   v.begin() + static_cast<long>((i + 1) * kBlock));
            }
            if (torn) return;
            return done(0);
        }
        }
        complain("SCSI command " + std::to_string(c[0]));
        ++stray;
        return done(0);
    }

    void query(const uint8_t *u, uint8_t *r) {
        r[0] = 0x36;
        std::memcpy(r + 12, u + 12, 4);
        if (u[12] == 1) {
            std::vector<uint8_t> d;
            if (u[13] == 2 && u[14] < 8) {
                const Lun &l = lun[u[14]];
                d.assign(0x2D, 0);
                d[1] = 2;
                d[2] = u[14];
                d[3] = l.enable;
                d[4] = l.boot;
                d[5] = l.protect;
                d[8] = l.type;
                d[10] = l.shift;
                for (int i = 0; i < 8; ++i)
                    d[11 + i] = static_cast<uint8_t>(l.blocks >> (56 - 8 * i));
            } else if (u[13] == 0) {
                d.assign(0x59, 0);
                d[16] = 0x03;
                d[17] = 0x10;
            } else {
                r[6] = 0xF9;
                return;
            }
            d[0] = static_cast<uint8_t>(d.size());
            r[11] = r[19] = d[0];
            std::memcpy(r + 32, d.data(), d.size());
        } else if (u[12] == 5 && u[13] == 1) {
            if (init_flag && init_polls && --init_polls == 0) {
                init_flag = false;
                initialised = true;
            }
            r[23] = init_flag;
        } else if (u[12] == 6 && u[13] == 1) {
            init_flag = true;
            init_polls = 3;
        } else {
            complain("query " + std::to_string(u[12]) + " of " + std::to_string(u[13]));
        }
    }
};

} // namespace ufsmodel

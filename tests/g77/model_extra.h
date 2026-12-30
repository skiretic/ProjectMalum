// SPDX-License-Identifier: MIT
// model.h, extended for jm_extra_test.cpp. Added: a hook before each register access, how often a chain begins, a check of the
// configuration, a failure bit that comes after the status, and bus errors. All additions are marked EXTRA.
// A model of the Mali-G77's job manager and MMU, and of a memory that the GPU does not snoop. For tests on
// the host. It is written from the register description; it can only show that the driver is consistent with
// that description, not that the description is right.
#pragma once
#include "g77_desc.h"
#include "g77_jm.hpp"
#include <functional>
#include <map>
#include <stdio.h>
#include <stdlib.h>
#include <vector>

extern int errors;
inline int error_limit = 20;
inline bool go_on = false; /* a macOS in QEMU: without its GPU everything would look like a hang */
#define CHECK(c, ...) do { if (!(c)) { errors++; if (errors <= error_limit + 1) { printf("%s:%d: %s ", __FILE_NAME__, __LINE__, #c); printf("" __VA_ARGS__); puts(""); } if (errors > error_limit && !go_on) exit(1); } } while (0)

#include "model_power.h"

namespace g77 {
struct Memory : TableMemory {
    virtual ~Memory() = default; // cpu: what the CPU wrote, ram: what the GPU sees
    static constexpr u64 Base = 0x100000000ull;
    std::vector<u64> cpu, ram;
    std::vector<u64> pool;
    size_t used = 0;
    explicit Memory(size_t pages) : cpu(pages * 512), ram(pages * 512) {
        for (size_t i = pages; i--;) pool.push_back(Base + i * 4096);
    }
    u64 alloc() override {
        if (pool.empty()) return 0;
        const u64 pa = pool.back();
        pool.pop_back();
        used++;
        memset(at(pa), 0, 4096);
        clean(at(pa), 512);
        return pa;
    }
    void free(u64 pa) override { pool.push_back(pa); used--; }
    u64 *at(u64 pa) override { return &cpu[(pa - Base) / 8]; }
    void clean(u64 *e, size_t n) override { memcpy(&ram[e - cpu.data()], e, n * 8); }
    virtual void *gpu(u64 pa) { return pa >= Base && (pa - Base) / 8 < ram.size() ? (char *)ram.data() + (pa - Base) : nullptr; }
};

struct Model : Io {
    Memory &m;
    std::map<u32, u32> r;
    struct S { bool active = false, pending = false, halted = false, stuck = false, faulted = false, stop = false, walking = false; u64 head = 0, at = 0; u32 config = 0, status = 0; } s[Slots];
    std::map<std::pair<unsigned, u64>, u64> tlb;
    struct As { u64 root = 0; bool on = false; } as[16];
    u32 raw = 0, state = 0, mmu_raw = 0, gpu_raw = 0, reads = 0, writes = 0;
    unsigned resets = 0;
    u64 us = 0, executed = 0;
    u32 cores = 0x660067;
    PowerModel power{us}; // when a reset is over and the parts are ready
    // A job whose access has no translation waits, also after a hard stop, and an update with the same tables does not end it:
    // seen on the device on 2026-12-27. It ends when its address space is switched off or the GPU is reset. The update looks
    // the address up again; it is not known if that is reported ('repeats').
    bool repeats = false;
    // failures: a job does not even end when its address space is switched off, so many times; the MMU takes no
    // commands until a reset; job interrupts that no clear removes
    unsigned offs_ignored = 0;
    bool mmu_busy = false;
    u32 raw_stuck = 0;
    bool lock_waits = false; // a LOCK is not done while a job of its address space waits for a translation
    u32 locking = 0;
    unsigned resets_while_waiting = 0;
    bool waits(unsigned a) {
        bool w = false;
        for (auto &x : s) w |= x.active && x.faulted && (x.config & 15) == a;
        if (!w) locking &= ~(1u << a);
        return w && locking >> a & 1;
    }
    // Not seen on the device, only suspected: while a slot takes over the next job, JobState and the next registers show
    // nothing. 1: the slot's registers still show the job before, 2: its configuration is the new one already.
    unsigned gap = 0;
    u32 idle_status = 0; // of a slot whose job ended well: 0 on the device (2026-12-28); the job's header has the 1
    struct { bool on = false; u64 until = 0, head = 0; u32 config = 0; } loading[Slots];
    void load(unsigned n) {
        auto &l = loading[n];
        l.on = false;
        s[n] = S{.active = true, .pending = s[n].pending, .head = l.head, .config = l.config, .status = 8};
        begins(n); // EXTRA
    }
    // How jobs were started: next to another one, or without a flush of their whole address space since the last start
    unsigned together = 0, unflushed = 0;
    u32 flushed = 0;
    bool caches_stuck = false, cores_stuck = false; // no answer; a reset mends the cores
    unsigned rests = 0;
    // EXTRA
    std::function<void(bool write, u32 reg, u32 value)> hook; // before each access; what it does with the registers is not hooked
    bool in_hook = false;
    void before(bool wr, u32 reg, u32 v) { if (hook && !in_hook) in_hook = true, hook(wr, reg, v), in_hook = false; }
    std::map<u64, unsigned> begun; // by the address of the chain
    unsigned began_off = 0;        // jobs that began while their address space was switched off
    void begins(unsigned n) { begun[s[n].head]++; began_off += !as[s[n].config & 15].on; }
    struct Start { unsigned slot; u64 head; u32 config, flush_id; };
    std::vector<Start> starts;
    void check_start(unsigned n) {
        const u32 b = 0x1840 + n * 0x80, c = r[b + 0x18];
        starts.push_back({n, r[b] | (u64)r[b + 4] << 32, c, r[b + 0x30]});
        CHECK(!s[n].pending && !(c & 0xfff0c4f0 & ~0x4000u), "configuration %x", c);
        CHECK((c >> 14 & 1) == (r[b + 0x30] != 0) && !r[b + 0x14]);
        if (s[n].active) CHECK((c ^ s[n].config) >> 11 & 1, "two jobs with one mark");
    }
    bool late_bit = false; // the status shows a failure before the raw bit does (H5); the bit comes with the slot's next step
    u32 bit_due = 0;
    bool bus_hangs = false, bus_broken = false; // after a bus error the next fragment jobs hang, until a reset (H11)
    bool late_report = false; // a stopped job faults once more just before it ends
    bool first_job_lost = true, &reset_fails = power.fails, slow_start = false;
    explicit Model(Memory &memory) : m(memory) {}

    u32 read(u32 reg) override {
        before(false, reg, 0); // EXTRA
        reads++;
        power.access(reg);
        switch (reg) {
        case 0x140: return power.ready(PowerModel::Cores); case 0x150: return power.ready(PowerModel::Tiler); case 0x160: return power.ready(PowerModel::L2);
        case 0x000: return 0x90800010; case 0x014: return 0x2830; case 0x018: return 0xff; case 0x01c: return 7;
        case 0x100: return cores; case 0x110: return 1; case 0x120: return 1; case 0x020: return gpu_raw | power.event();
        case 0x1000: return raw | raw_stuck; case 0x1010: return state; case 0x2000: return mmu_raw;
        case 0x02c: return (gpu_raw | power.event()) & r[0x028]; case 0x100c: return raw & r[0x1008]; case 0x200c: return mmu_raw & r[0x2008]; }
        if (mmu_busy && reg >= 0x2400 && reg < 0x2800 && (reg & 0x3f) == 0x28) return 1;
        if (reg >= 0x2400 && reg < 0x2800 && (reg & 0x3f) == 0x28) return waits((reg - 0x2400) / 0x40);
        for (unsigned n = 0; n < Slots; n++) {
            if (reg == 0x1824 + n * 0x80) return s[n].status;
            if (reg == 0x1800 + n * 0x80) return (u32)s[n].head;
            if (reg == 0x1818 + n * 0x80) return s[n].config;
            if (reg == 0x1860 + n * 0x80) return s[n].pending;
        }
        return r.count(reg) ? r[reg] : 0;
    }
    void write(u32 reg, u32 v) override {
        before(true, reg, v); // EXTRA
        writes++;
        power.access(reg);
        if (reg == 0x030) {
            if (v == 8) { // clean and invalidate the caches
                CHECK(power.ready(PowerModel::L2));
                if (!caches_stuck) gpu_raw |= 1u << 17;
                return;
            }
            if (!power.command(v, r[0x028], r[0x1008], r[0x2008])) return;
            for (auto &x : s) resets_while_waiting += x.active && x.faulted;
            locking = 0;
            for (auto &x : s) x = S{};
            bit_due = 0, bus_broken = false; // EXTRA
            for (auto &l : loading) l = {};
            mmu_busy = cores_stuck = false; offs_ignored = 0;
            r.clear(); tlb.clear(); translations_dropped(); raw = state = mmu_raw = 0;
            for (auto &a : as) a = As{};
            if (power.opens_masks) r[0x028] = r[0x1008] = r[0x2008] = ~0u;
            resets++;
            return;
        }
        if (reg == 0x024) { gpu_raw &= ~v; power.clear(v); return; }
        if (reg == 0x1a0) {
            CHECK(!r[0x028] && !r[0x1008] && !r[0x2008], "interrupts on during the power-up");
            CHECK(!(gpu_raw & (0x81 | 1u << 17)), "old events left");
            return power.on(PowerModel::L2, v, r[0x304] == 31);
        }
        if (reg == 0x180) return power.on(PowerModel::Cores, cores_stuck ? 0 : v, r[0xf04] == 1u << 29);
        if (reg == 0x190) return power.on(PowerModel::Tiler, v, true);
        if (reg == 0x1c0) {
            for (auto &x : s) CHECK(!x.active && !x.pending, "cores off under a job");
            rests++, power.off(PowerModel::Cores);
            return;
        }
        if (reg == 0x1d0) return power.off(PowerModel::Tiler);
        if (reg == 0x1004) {
            raw &= ~v;
            for (unsigned n = 0; n < Slots; n++)
                if (v & 0x10001u << n) {
                    state &= ~(0x10001u << n);
                    state |= (u32)s[n].active << n | (u32)s[n].pending << (16 + n);
                    if (v >> (16 + n) & 1) s[n].halted = false;
                }
            return;
        }
        if (reg == 0x2004) { mmu_raw &= ~v; return; }
        if (reg >= 0x1800 && reg < 0x1800 + Slots * 0x80) {
            const unsigned n = (reg - 0x1800) / 0x80, o = (reg - 0x1800) % 0x80;
            if (o >= 0x40 && o != 0x60) CHECK(!s[n].pending, "next registers written while a job waits in them");
            if (o == 0x60 && v == 1) {
                const u32 bit = 1u << (r[0x1858 + n * 0x80] & 15);
                for (unsigned i = 0; i < Slots; i++) together += s[i].active || s[i].pending || loading[i].on;
                unflushed += !(flushed & bit);
                flushed = 0;
            }
            if (o == 0x60 && v == 1) check_start(n); // EXTRA
            if (o == 0x60) { CHECK(power.ready(PowerModel::Cores) == 0x660067 && power.ready(PowerModel::Tiler) == 1 && power.ready(PowerModel::L2) == 1 && r[0xf00] == 15u << 16); s[n].pending = v == 1; if (v == 1 && !s[n].active && !loading[n].on && !(slow_start && rand() % 2)) step(n); return; }
            if (o == 0x20) {
                CHECK(v == 5 || v == 7);
                if (s[n].active && (s[n].config >> 11 & 1) == (v == 7) && !s[n].stuck) { if (s[n].walking) s[n].stop = true; else end(n, 4); }
                return;
            }
        }
        if (reg >= 0x2400 && reg < 0x2800 && (reg & 0x3f) == 0x18) {
            const unsigned a = (reg - 0x2400) / 0x40;
            const u32 b = reg - 0x18;
            CHECK(!mmu_busy && !waits(a), "a command to a busy MMU");
            if (v == 2) {
                if (lock_waits) locking |= 1u << a;
            } else if (v == 1) {
                as[a].on = (r[b + 0x30] & 15) == 6;
                for (unsigned n = 0; n < Slots; n++)
                    if (s[n].active && s[n].walking && (s[n].config & 15) == a) {
                        if (as[a].on) {
                            if (repeats) fault(n, s[n].at);
                        } else if (offs_ignored) offs_ignored--;
                        else end(n, s[n].stop ? 4 : 0xc3), mmu_raw |= late_report && rand() % 2 ? 1u << a : 0;
                    }
                as[a].root = r[b] | (u64)r[b + 4] << 32;
                CHECK(!as[a].on || (r[b + 0x30] == 0x420001c6 && r[b + 8] == 0x8f4c));
            } else if (v == 5 || v == 4) {
                const u64 lock = r[b + 0x10] | (u64)r[b + 0x14] << 32;
                const unsigned width = (lock & 63) + 1;
                if (v == 5 && width == 48) flushed |= 1u << a;
                translations_dropped();
                for (auto i = tlb.begin(); i != tlb.end();)
                    i = i->first.first == a && !((i->first.second ^ lock) >> width) ? tlb.erase(i) : std::next(i);
            }
            return;
        }
        r[reg] = v;
    }
    void delay_us(u32 n) override {
        us += n;
        for (unsigned i = 0; i < Slots; i++)
            if (loading[i].on && us >= loading[i].until) load(i);
    }
    u64 now_us() override { return us; }
    // a job with shaders; false: this model has none. bad: the address of a page fault
    virtual bool shade(unsigned as, u64 job, unsigned type, u32 *status, u64 *bad) { (void)as, (void)job, (void)type, (void)status, (void)bad; return false; }
    virtual void translations_dropped() {}

    // returns a pointer to 'size' bytes that must not cross a page
    void *translate(unsigned a, u64 va, bool wr) {
        if (!as[a].on) return nullptr;
        auto [i, fresh] = tlb.try_emplace({a, va >> 12 << 12}, 0);
        if (fresh) {
            u64 table = as[a].root, e = 0;
            for (unsigned l = 0; l < 4; l++) {
                const u64 *t = (u64 *)m.gpu(table);
                e = t ? t[va >> (39 - 9 * l) & 511] : 0;
                if (!(e & 1)) { tlb.erase(i); return nullptr; }
                if (l == 3 || !(e & 2)) { e = (e & ~0xfffull) + (l == 2 ? va & 0x1ff000 : 0) + (e & 0xfff); break; }
                table = e & 0xfffffffff000ull;
            }
            i->second = e;
        }
        const u64 e = i->second;
        if (!(e >> 10 & 1) || (wr && e >> 7 & 1)) return nullptr;
        return m.gpu((e & 0xfffffffff000ull) + (va & 0xfff));
    }
    void end(unsigned n, u32 status) {
        s[n].active = false; s[n].status = status == 1 ? idle_status : status; s[n].stuck = s[n].faulted = s[n].walking = false;
        if (status == 1) raw |= 1u << n;
        else { (late_bit ? bit_due : raw) |= 0x10000u << n; s[n].halted = true; } // EXTRA: late_bit
    }
    void fault(unsigned n, u64 va) {
        const unsigned a = s[n].config & 15;
        s[n].faulted = s[n].walking = true, s[n].at = va; // the job waits for the translation
        r[0x2400 + a * 0x40 + 0x1c] = 0x2c3; r[0x2400 + a * 0x40 + 0x20] = (u32)va; r[0x2400 + a * 0x40 + 0x24] = va >> 32;
        mmu_raw |= 1u << a;
    }
    // One thing happens in a slot: a waiting job starts, or the running chain runs to its end.
    bool step(unsigned n) {
        S &x = s[n];
        if (const u32 b = bit_due & 0x10000u << n) return raw |= b, bit_due &= ~b, true; // EXTRA
        if (loading[n].on) return load(n), true;
        if (!x.active) {
            if (!x.pending || x.halted) return false;
            const u32 b = 0x1840 + n * 0x80;
            if (gap && resets >= 2) {
                loading[n] = {true, us + 1 + rand() % 2, r[b] | (u64)r[b + 4] << 32, r[b + 0x18]};
                x.pending = false;
                if (gap == 2) x.config = r[b + 0x18];
                return true;
            }
            x = S{.active = true, .head = r[b] | (u64)r[b + 4] << 32, .config = r[b + 0x18], .status = 8};
            CHECK(r[b + 0x10] == 0x660067);
            begins(n); // EXTRA
            if (first_job_lost && resets < 2) { x.active = false; x.status = 0; }
            return true;
        }
        if (x.faulted || x.stuck) return false;
        if (bus_broken && !n) return x.stuck = true; // EXTRA
        const unsigned a = x.config & 15;
        u64 bad = 0;
        for (u64 va = x.head; va;) {
            u32 *j = (u32 *)translate(a, va, true);
            if (!j) { fault(n, va); return true; }
            const unsigned type = j[4] >> 1 & 127;
            if (type == G77_JOB_WRITE_VALUE) {
                const u64 to = j[8] | (u64)j[9] << 32;
                u32 *p = (u32 *)translate(a, to, true);
                if (!p) { fault(n, to); return true; }
                *p = j[12];
            } else if (u32 status = 0; shade(a, va, type, &status, &bad)) {
                if (x.stuck) return true;
                if (bad) { fault(n, bad); return true; }
                if (status != 1) { j[0] = status; end(n, status); return true; }
            } else if (type == 126) { x.stuck = true; return true;   // hangs, does not react to a stop
            } else if (type == 124) { bus_broken = bus_hangs; j[0] = 0x48; end(n, 0x48); return true; // EXTRA: bus error
            } else if (type == 125) { x.faulted = true; return true; // hangs, can be stopped
            } else if (type != G77_JOB_NULL && type != G77_JOB_CACHE_FLUSH) { j[0] = 0x58; end(n, 0x58); return true; }
            j[0] = 1;
            va = j[6] | (u64)j[7] << 32;
        }
        executed++;
        end(n, 1);
        return true;
    }
};

} // namespace g77

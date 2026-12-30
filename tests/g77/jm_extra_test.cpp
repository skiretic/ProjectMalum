// SPDX-License-Identifier: MIT
// More tests of the job slots in g77_jm.cpp: the gaps that section 4 of the specification lists, and the races of 3.3.
#include <functional>
#include <map>
#include <memory>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#define private public // the wrap of the job numbers cannot be reached by counting
#include "g77_jm.hpp"
#undef private
#include "model_extra.h"
using namespace g77;

int errors;

struct Rig final : Events {
    struct Entry { Slot slot; u32 number, status; };
    std::vector<Entry> jobs;
    unsigned faults = 0;
    std::function<void(const Entry &)> look;
    void job_finished(Slot slot, u32 number, void *, u32 status) override {
        jobs.push_back({slot, number, status});
        if (look) look(jobs.back());
    }
    void mmu_fault(unsigned, u32, u64) override { faults++; }

    static constexpr u64 VA = 0x10000000;
    static constexpr u32 Out = 0x80000, Bad = 0xdead0000;
    Memory m{2048};
    Model g{m};
    Gpu gpu{g, *this};
    PageTable t[2];
    std::vector<u64> pages[2];
    Rig() {
        for (int i = 0; i < 2; i++) {
            CHECK(t[i].init(m));
            for (int p = 0; p < 256; p++) {
                pages[i].push_back(m.alloc());
                CHECK(t[i].map(VA + p * 4096ull, pages[i][p], 4096, MapWrite));
            }
        }
        CHECK(gpu.start() == Gpu::Error::None && gpu.bind(0, t[0]) && gpu.bind(1, t[1]));
    }
    u32 result(int as, u32 off) { return *(u32 *)m.gpu(pages[as][off >> 12] + (off & 4095)); }
    u64 chain(int as, u32 index, unsigned type, u32 value = 0, u64 target = 0) {
        u32 *j = (u32 *)m.at(pages[as][index * 256 >> 12]) + (index * 256 & 4095) / 4;
        memset(j, 0, 256);
        g77_job_header(j, type, 1, 0, 0, 0, 0);
        if (type == G77_JOB_WRITE_VALUE) g77_write_value(j, G77_WRITE_U32, target, value);
        m.clean((u64 *)j, 32);
        return VA + index * 256;
    }
    // a job that writes its index, at Out + 4 * index
    Job good(u32 i, int as = 0) { return {.chain = chain(as, i, G77_JOB_WRITE_VALUE, i, VA + Out + 4 * i), .as = (uint8_t)as}; }
    Job kind(u32 i, unsigned type, int as = 0) { return {.chain = chain(as, i, type), .as = (uint8_t)as}; }
    Job faulty(u32 i, int as = 0) { return {.chain = chain(as, i, G77_JOB_WRITE_VALUE, 1, Bad), .as = (uint8_t)as}; }
    unsigned begun(u32 i) { return g.begun[VA + i * 256]; }
    bool is(size_t i, Slot slot, u32 number, u32 status) {
        return i < jobs.size() && jobs[i].slot == slot && jobs[i].number == number && jobs[i].status == status;
    }
    void run() {
        for (bool moved = true; moved;) {
            moved = (int)g.step(0) | (int)g.step(1);
            if (g.read(0x200c)) gpu.mmu_interrupt(), moved = true;
            if (g.raw) gpu.job_interrupt(), moved = true;
        }
    }
    // Once, right before the driver writes (or reads) this register
    void once(bool wr, u32 reg, std::function<void()> f) {
        g.hook = [=, done = false](bool w, u32 r, u32) mutable { if (!done && w == wr && r == reg) done = true, f(); };
    }
};
using R = std::unique_ptr<Rig>;
static R rig() { return std::make_unique<Rig>(); }
enum : unsigned { BusError = 124, Hang = 125, DeadHang = 126 };

// 1. The current job ends between the decision to stop it and the stop. The next one must not be hit.
static void stop_hits_nobody_else() {
    for (bool by_watch : {true, false}) {
        auto r = rig();
        r->gpu.submit(Vertex, r->kind(1, Hang)), r->gpu.submit(Vertex, r->good(2, 1));
        r->g.step(1);
        r->gpu.watch(1, 800);
        r->once(true, 0x18a0, [&] { r->g.end(1, 1), r->g.step(1); CHECK(r->g.s[1].active); });
        if (by_watch) r->gpu.watch(1000, 800);
        else r->gpu.stop_space(0);
        r->run();
        CHECK(r->is(0, Vertex, 1, Done) && r->is(1, Vertex, 2, Done) && r->jobs.size() == 2);
        CHECK(r->result(1, Rig::Out + 8) == 2 && r->begun(2) == 1);
        CHECK(!r->gpu.resets());
    }
}

// 2. The wrap of the numbers: never 0, in order, and 'after' works across it.
static void wrap() {
    auto r = rig();
    for (auto &l : r->gpu.lines_) l.last = 0xffffffe0;
    u32 want[2] = {0xffffffe1, 0xffffffe1}, sent[2] = {0xffffffe1, 0xffffffe1};
    std::map<u32, bool> bad;
    r->look = [&](const Rig::Entry &e) {
        CHECK(e.number && e.number == want[e.slot], "%x", e.number);
        if (!++want[e.slot]) want[e.slot] = 1;
        CHECK(e.status == (e.slot == Vertex ? (bad[e.number] ? 0x58 : Done) : (bad[e.number] ? Terminated : Done)), "%x %x", e.number, e.status);
    };
    r->gpu.hold(true);
    for (u32 round = 0; round < 4; round++) {
        for (u32 i = 0; i < 40; i++) {
            const u32 k = i + 40 * (round % 2);
            const bool b = i % 5 == 3;
            bad[sent[Vertex]] = b;
            const u32 n = r->gpu.submit(Vertex, r->kind(1 + k, b ? 99 : G77_JOB_NULL));
            CHECK(n == sent[Vertex]);
            Job f = r->good(100 + k);
            f.after_slot = Vertex, f.after = n;
            CHECK(r->gpu.submit(Fragment, f) == n);
            for (Slot s : {Fragment, Vertex}) if (!++sent[s]) sent[s] = 1;
        }
        r->gpu.hold(false), r->run(), r->gpu.hold(true);
        CHECK(!r->gpu.queued(Vertex) && !r->gpu.queued(Fragment));
    }
    CHECK(r->jobs.size() == 320 && want[0] < 0x100);
    // The last 64 results are remembered, each on its own number, on both sides of the wrap; an older one counts as good.
    for (u32 last : {200u, 0xffffff00u, 0xfffffff0u, 0xffffffffu - 63}) {
        auto q = rig();
        q->gpu.lines_[Vertex].last = last;
        const u32 failed = q->gpu.submit(Vertex, q->kind(1, 99));
        q->run();
        for (u32 newer = 1; newer <= 65; newer++) {
            const u32 n = q->gpu.submit(Vertex, q->kind(2, G77_JOB_NULL));
            q->run();
            Job f = q->kind(3, G77_JOB_NULL), g = q->kind(3, G77_JOB_NULL), h = q->kind(3, G77_JOB_NULL);
            f.after_slot = g.after_slot = h.after_slot = Vertex, f.after = failed, g.after = n, h.after = failed, h.only_order = true;
            const u32 number = q->gpu.submit(Fragment, f);
            q->run();
            CHECK(q->jobs.back().number == number && q->jobs.back().status == (newer < 64 ? Terminated : Done), "%u newer", newer);
            q->gpu.submit(Fragment, g), q->run();
            CHECK(q->jobs.back().status == Done);
            q->gpu.submit(Fragment, h), q->run();
            CHECK(q->jobs.back().status == Done);
        }
    }
}

// 3. The waiting job is of the faulting address space and the current one is not, and the reverse.
static void mixed_spaces() {
    for (int late : {0, 1, 2}) { // 1, 2: the current job ends just before or just after the next place is looked at
        auto r = rig();
        r->gpu.submit(Vertex, r->good(1, 1)), r->gpu.submit(Vertex, r->good(2, 0)), r->gpu.submit(Fragment, r->faulty(3, 0));
        r->g.step(0); // the first of each slot has begun with submit()
        CHECK(r->g.s[1].active && r->g.s[1].pending && r->g.mmu_raw);
        const auto end = [&] { r->g.step(1), r->g.step(1); };
        if (late == 1) r->once(false, 0x18e0, end);
        if (late == 2) r->once(true, 0x18e0, end);
        r->gpu.mmu_interrupt();
        r->g.hook = nullptr;
        if (!late) CHECK(r->g.s[1].active && !r->g.s[1].pending && !r->gpu.holds_space(0) == !r->gpu.active(Fragment));
        r->g.step(1);
        r->run();
        CHECK(r->jobs.size() == 3 && r->faults == 1 && !r->gpu.resets() && r->result(1, Rig::Out + 4) == 1);
        CHECK(r->begun(1) == 1 && r->begun(2) == 1);
        for (auto &e : r->jobs) {
            if (e.slot == Fragment) CHECK(e.status == Terminated);
            else if (e.number == 1 || !late) CHECK(e.status == Done);
            else CHECK(e.status == Terminated); // it had begun
        }
        if (!late) CHECK(!r->g.began_off && r->result(0, Rig::Out + 8) == 2);
    }
    // the current one faults, the waiting one is of the other address space
    auto r = rig();
    r->gpu.submit(Vertex, r->faulty(1, 0)), r->gpu.submit(Vertex, r->good(2, 1)), r->gpu.submit(Vertex, r->good(3, 0));
    r->run();
    CHECK(r->is(0, Vertex, 1, Terminated) && r->is(1, Vertex, 2, Done) && r->is(2, Vertex, 3, Done));
    CHECK(r->faults == 1 && !r->gpu.resets() && !r->g.began_off && r->begun(1) == 1 && r->begun(2) == 1 && r->begun(3) == 1);
    {   // While a job stays in a switched-off address space, no other job of it starts, in no slot. Other address spaces go on.
        auto h = rig();
        h->g.offs_ignored = 1;
        h->gpu.submit(Fragment, h->faulty(1, 0)), h->g.step(0);
        h->gpu.mmu_interrupt();
        CHECK(h->gpu.off_ == 1 && h->gpu.active(Fragment));
        h->gpu.submit(Vertex, h->good(2, 1)), h->run();
        CHECK(h->is(0, Vertex, 1, Done));
        h->gpu.submit(Vertex, h->good(3, 0)), h->run();
        CHECK(!h->gpu.active(Vertex) && !h->begun(3));
        for (u64 time = 0; time < 1000; time += 101) h->gpu.watch(time, 800), h->run();
        CHECK(h->is(1, Fragment, 1, Terminated) && h->is(2, Vertex, 2, Done) && h->gpu.resets() == 1 && !h->g.began_off);
    }
    {   // An MMU that does not answer: a reset is due, and nothing starts before it.
        auto h = rig();
        h->gpu.submit(Vertex, h->faulty(1, 0)), h->g.step(1);
        h->g.mmu_busy = true;
        h->gpu.mmu_interrupt();
        h->gpu.submit(Fragment, h->good(2, 1));
        CHECK(!h->gpu.active(Fragment));
        h->gpu.watch(1, 800), h->run();
        CHECK(h->is(0, Vertex, 1, Terminated) && h->is(1, Fragment, 1, Done) && h->gpu.resets() == 1);
    }
    // The fault's report comes after the job has ended: the next job of the address space is not blamed.
    auto q = rig();
    q->gpu.submit(Vertex, q->kind(1, 99)), q->gpu.submit(Vertex, q->good(2));
    q->g.step(1), q->g.step(1);
    q->g.mmu_raw |= 1;
    q->gpu.job_interrupt();
    CHECK(q->faults == 1);
    q->run();
    CHECK(q->is(0, Vertex, 1, 0x58) && q->is(1, Vertex, 2, Done) && q->begun(2) == 1 && !q->gpu.resets());
}

// A waiting job is taken back just as it moves up.
static void take_back_or_not() {
    for (int late : {0, 1}) { // 1: the good end of the job before it shows only a little later
        auto r = rig();
        r->gpu.submit(Vertex, r->good(1, 1)), r->gpu.submit(Vertex, r->kind(2, Hang, 0)), r->gpu.submit(Fragment, r->faulty(3, 0));
        r->g.step(0);
        u32 raw = 0;
        bool moved = false;
        r->g.hook = [&](bool w, u32 reg, u32) {
            if (moved || !w || reg != 0x18e0) return;
            moved = true;
            r->g.step(1);
            if (late) raw = r->g.raw & 2, r->g.raw &= ~2u;
            r->g.step(1);
        };
        r->gpu.stop_space(0);
        r->g.hook = nullptr;
        CHECK(moved && r->gpu.lines_[Vertex].placed == 2 && r->gpu.holds_space(0) && !r->g.s[1].active); // the stop has hit it
        r->g.raw |= raw;
        r->run();
        for (u64 t = 0; t < 4000; t += 100) r->gpu.watch(t, 800), r->run();
        CHECK(r->jobs.size() == 3 && r->begun(1) == 1 && r->begun(2) == 1 && !r->gpu.resets());
        for (auto &e : r->jobs) CHECK(e.status == (e.slot == Vertex && e.number == 1 ? Done : Terminated));
    }
    // It does not move up, but the slot still shows an older job with the same mark, for longer than the driver waits.
    auto r = rig();
    r->g.gap = 1;
    r->gpu.submit(Vertex, r->good(1, 1)), r->run();
    r->gpu.submit(Vertex, r->good(2, 1)), r->gpu.submit(Vertex, r->good(3, 0));
    CHECK(r->g.loading[1].on && r->g.s[1].pending);
    r->g.loading[1].until = r->g.us + 100;
    r->gpu.stop_space(0);
    CHECK(!r->g.s[1].pending && r->gpu.lines_[Vertex].placed == 1 && !r->gpu.holds_space(0));
    r->run();
    CHECK(r->is(0, Vertex, 1, Done) && r->is(1, Vertex, 2, Done) && r->is(2, Vertex, 3, Done) && r->jobs.size() == 3);
    CHECK(r->begun(2) == 1 && r->begun(3) == 1 && r->result(0, Rig::Out + 12) == 3 && !r->gpu.resets());
    // nothing waits: no register is touched
    const u32 used = r->g.reads + r->g.writes;
    r->gpu.stop_space(0);
    CHECK(r->g.reads + r->g.writes == used);
}

// JobState runs ahead of the slot: the second job ends between the looks. Counted, but reported at once.
static void early_looks() {
    for (u32 order : {0u, (u32)AskSlot})
        for (unsigned look : {1u, 2u}) { // the job is over from this look on
            auto r = rig();
            r->gpu.set_order(order);
            r->gpu.submit(Vertex, r->good(1)), r->gpu.submit(Vertex, r->good(2));
            r->g.step(1), r->g.step(1);
            unsigned looks = 0;
            r->g.hook = [&](bool w, u32 reg, u32) {
                if (!w && reg == 0x1010) r->g.state = 0;
                if (!w && reg == 0x18a4 && looks++ == look) r->g.step(1);
            };
            r->gpu.job_interrupt();
            const auto &e = r->gpu.ends(Vertex);
            const auto &x = r->gpu.last_early();
            CHECK(looks == 3 && r->jobs.size() == 2 && r->is(1, Vertex, 2, Done) && r->result(0, Rig::Out + 8) == 2);
            CHECK(e.both == 1 && e.early == 1 && !e.kept && x.number == 2 && x.looks == 3);
            CHECK(x.at[look - 1].status == 8 && x.at[look].status == 0 && x.at[2].status == 0);
            r->g.hook = nullptr;
            r->gpu.submit(Vertex, r->good(3)), r->run();
            CHECK(r->is(2, Vertex, 3, Done) && r->result(0, Rig::Out + 12) == 3 && !e.lost);
        }
}

// 4. A reset ends the current job; none runs twice, also if the first had ended and nobody had noticed.
static void reset_runs_none_twice() {
    for (int ended : {0, 1, 2}) {
        auto r = rig();
        r->gpu.submit(Vertex, r->good(1)), r->gpu.submit(Vertex, r->good(2)), r->gpu.submit(Vertex, r->good(3)), r->gpu.submit(Vertex, r->good(4));
        if (ended) r->g.step(1), r->g.step(1); // the first is over, the second runs
        if (ended == 2) r->g.step(1);          // or is over as well
        r->g.mmu_busy = true;
        CHECK(r->gpu.flush(0, Rig::VA, 4096) && r->gpu.resets() == 1);
        r->run();
        const u32 told = r->jobs[ended].status; // of the one that ran
        CHECK(r->jobs.size() == 4);
        CHECK(ended == 2 ? told == Done : told == Terminated || told == Lost);
        for (u32 i = 1; i <= 4; i++) {
            CHECK(r->begun(i) == 1, "job %u of case %d began %u times", i, ended, r->begun(i));
            CHECK(r->jobs[i - 1].number == i && (i == (u32)ended + 1 || r->jobs[i - 1].status == Done));
        }
    }
    {   // whom a reset hits by chance is Lost; the one that had been told to stop is Terminated
        auto r = rig();
        r->gpu.submit(Vertex, r->kind(1, DeadHang)), r->gpu.submit(Fragment, r->kind(2, DeadHang)), r->gpu.submit(Fragment, r->good(3));
        r->g.step(1), r->g.step(1);
        r->gpu.watch(0, 800);
        r->g.step(0), r->g.step(0);
        r->gpu.stop_space(3); // nobody's
        r->gpu.lines_[Fragment].fly(0) = {}; // as if it had come later
        r->gpu.watch(801, 800);
        r->gpu.watch(902, 800);
        CHECK(r->gpu.resets() == 1 && r->jobs.size() == 2 && r->is(0, Fragment, 1, Lost) && r->is(1, Vertex, 1, Terminated));
        r->run();
        CHECK(r->is(2, Fragment, 2, Done) && r->begun(3) == 1);
    }
}

// 5. A bus error: reported, the jobs that wait for it do not run, and a hang that follows is cured by the watch.
static void bus_error() {
    auto r = rig();
    r->g.bus_hangs = true;
    const u32 n = r->gpu.submit(Vertex, r->kind(1, BusError));
    Job f = r->good(2);
    f.after_slot = Vertex, f.after = n;
    r->gpu.submit(Fragment, f), r->gpu.submit(Fragment, r->good(3)), r->gpu.submit(Fragment, r->good(4));
    for (u64 t = 0; t < 3000; t += 100) r->run(), r->gpu.watch(t, 800);
    CHECK(r->is(0, Vertex, 1, 0x48) && r->is(1, Fragment, 1, Terminated) && r->is(2, Fragment, 2, Terminated) && r->is(3, Fragment, 3, Done));
    CHECK(r->gpu.resets() == 1 && !r->begun(2) && r->begun(3) == 1);
}

// 6. The flushes at both ends, the flush number, and the cores of the next place (in the model).
static void flags() {
    auto r = rig();
    const auto send = [&](bool before, bool after, u32 id, int as) {
        Job j = r->kind(1, G77_JOB_NULL, as);
        j.keep_caches_before = before, j.keep_caches_after = after, j.flush_id = id;
        r->gpu.submit(Vertex, j), r->run();
        const auto x = r->g.starts.back();
        CHECK(x.head == j.chain && x.slot == Vertex && (x.config & 15) == (u32)as && x.flush_id == id);
        CHECK((x.config >> 8 & 3) == (before ? 0 : 3) && (x.config >> 12 & 3) == (after ? 0 : 3) && (x.config >> 14 & 1) == (id != 0));
    };
    for (unsigned i = 0; i < 16; i++) send(i & 1, i & 2, i & 4 ? 0x1234 : 0, i >> 3);
}

// 7, and the races of 3.3: the second job ends between the raw read and the clear, well or badly, its bit there or not yet.
static void second_ends() {
    for (u32 order : {0u, (u32)AskSlot})
        for (int how : {0, 1, 2, 3}) { // 0: well before the clear, 1: badly before it, 2: badly, bit later, 3: well after it
            auto r = rig();
            r->gpu.set_order(order);
            r->g.late_bit = how == 2;
            r->gpu.submit(Vertex, r->good(1));
            r->gpu.submit(Vertex, how == 1 || how == 2 ? r->kind(2, 99) : r->good(2));
            r->gpu.submit(Vertex, r->good(3));
            r->g.step(1), r->g.step(1); // the first is over, the second has begun
            r->once(how != 3, how == 3 ? 0x1010 : 0x1004, [&] { r->g.step(1); });
            r->gpu.job_interrupt();
            CHECK(r->jobs.size() == (how ? 1 : 2) && r->jobs[0].status == Done);
            r->run();
            CHECK(r->jobs.size() == 3 && r->is(1, Vertex, 2, how == 1 || how == 2 ? 0x58 : Done) && r->is(2, Vertex, 3, Done));
            const auto &e = r->gpu.ends(Vertex);
            CHECK(!e.early && !e.kept && !e.lost && !e.empty && r->begun(3) == 1);
        }
    {   // good, then bad, before anybody looks; and the job behind them
        auto r = rig();
        r->gpu.submit(Vertex, r->good(1)), r->gpu.submit(Vertex, r->kind(2, 99)), r->gpu.submit(Vertex, r->good(3));
        while (r->g.step(1)) {}
        r->run();
        CHECK(r->is(0, Vertex, 1, Done) && r->is(1, Vertex, 2, 0x58) && r->is(2, Vertex, 3, Done));
    }
    {   // a kept job that shows a failure without an interrupt is not taken for done
        auto r = rig();
        r->g.gap = 1;
        r->gpu.set_order(AskSlot);
        r->gpu.submit(Vertex, r->good(1)), r->gpu.submit(Vertex, r->kind(2, 99));
        r->g.step(1), r->g.step(1), r->g.step(1);
        r->gpu.job_interrupt();
        CHECK(r->gpu.ends(Vertex).kept == 1);
        while (r->g.step(1)) {}
        r->g.raw = 0;
        for (u64 t = 0; t < 2000; t += 100) r->gpu.watch(t, 800);
        CHECK(r->jobs.size() == 2 && r->jobs[1].status == Terminated && r->gpu.resets() == 1);
    }
    {   // a kept job that ends between two looks of the watch at the registers and at the interrupt
        auto r = rig();
        r->g.gap = 1;
        r->gpu.set_order(AskSlot);
        r->gpu.submit(Vertex, r->good(1)), r->gpu.submit(Vertex, r->good(2));
        r->g.step(1), r->g.step(1), r->g.step(1);
        r->gpu.job_interrupt();
        while (r->g.step(1)) {}
        const u32 raw = r->g.raw;
        r->g.raw = 0;
        r->gpu.watch(1, 800);
        r->once(false, 0x18e0, [&] { r->g.raw = raw; });
        r->gpu.watch(2, 800);
        CHECK(r->jobs.size() == 1 && !r->gpu.ends(Vertex).lost);
        r->run();
        CHECK(r->is(1, Vertex, 2, Done) && !r->gpu.ends(Vertex).lost);
    }
}

// The queue, 'after' within and across the slots, and what a job costs.
static void queue() {
    auto r = rig();
    CHECK(!r->gpu.submit(Vertex, {}) && !r->gpu.submit(Vertex, {.chain = 128, .as = 16}));
    r->gpu.hold(true);
    for (u32 i = 1; i <= Gpu::Queue; i++) CHECK(r->gpu.submit(Vertex, r->good(i)) == i);
    CHECK(!r->gpu.submit(Vertex, r->good(1)) && r->gpu.queued(Vertex) == 64 && !r->gpu.active(Vertex) && r->gpu.idle());
    CHECK(r->gpu.submit(Fragment, r->good(100)) == 1);
    r->gpu.hold(false), r->run();
    CHECK(r->jobs.size() == 65 && r->gpu.submit(Vertex, r->good(1)) == 65);
    r->run();
    // a chain of failures through both slots inside of one submit
    r->gpu.hold(true);
    r->jobs.clear();
    u32 last = r->gpu.submit(Vertex, r->kind(1, 99));
    for (u32 i = 0; i < 20; i++) {
        Job j = r->good(2 + i);
        j.after = last, j.after_slot = i % 2 ? Fragment : Vertex;
        last = r->gpu.submit(i % 2 ? Vertex : Fragment, j);
    }
    Job own = r->good(30); // after an earlier one of its own slot
    own.after = last, own.after_slot = Vertex, own.only_order = true;
    r->gpu.submit(Vertex, own);
    r->gpu.hold(false), r->run();
    CHECK(r->jobs.size() == 22 && r->jobs.back().status == Done && r->begun(30) == 2);
    for (u32 i = 1; i <= 20; i++) CHECK(r->jobs[i].status == Terminated && (r->jobs[i].slot == Fragment) == (i % 2));
    // cost of a job alone, from submit to end
    const Job j = r->good(1);
    const u32 reads = r->g.reads, writes = r->g.writes;
    r->gpu.submit(Vertex, j);
    while (r->g.step(1)) {}
    r->gpu.job_interrupt();
    printf("a job alone: %u reads, %u writes\n", r->g.reads - reads, r->g.writes - writes);
    CHECK(r->g.reads - reads <= 7 && r->g.writes - writes <= 8);
}

// The times of the watch
static void times() {
    for (bool brief : {false, true}) {
        auto r = rig();
        const u64 limit = brief ? 200 : 800;
        Job a = r->kind(1, DeadHang), b = r->kind(2, DeadHang);
        a.brief = b.brief = brief;
        r->gpu.submit(Vertex, a), r->gpu.submit(Vertex, b);
        r->run();
        unsigned stops = 0;
        r->g.hook = [&](bool w, u32 reg, u32) { stops += w && reg == 0x18a0; };
        r->gpu.watch(5000, 800), r->gpu.watch(5000 + limit, 800);
        CHECK(!stops);
        r->gpu.watch(5001 + limit, 800);
        CHECK(stops == 1);
        r->gpu.stop_space(0), r->gpu.stop_space(0); // told already
        CHECK(stops == 1);
        r->gpu.watch(5101 + limit, 800);
        CHECK(!r->gpu.resets());
        r->gpu.watch(5102 + limit, 800);
        CHECK(r->gpu.resets() == 1 && r->is(0, Vertex, 1, Terminated) && r->jobs.size() == 1);
        r->run(); // the one behind it has its own time
        r->gpu.watch(9000, 800), r->gpu.watch(9000 + limit, 800);
        CHECK(stops == 1);
        r->gpu.stop_space(0);
        CHECK(stops == 2);
        r->gpu.watch(20000, 800); // the order is seen here
        r->gpu.watch(20100, 800);
        CHECK(r->gpu.resets() == 1);
        r->gpu.watch(20101, 800);
        CHECK(r->gpu.resets() == 2 && r->is(1, Vertex, 2, Terminated));
    }
    // held or without cores: nothing enters, whatever is called
    auto r = rig();
    r->gpu.hold(true);
    r->gpu.submit(Vertex, r->good(1)), r->gpu.submit(Fragment, r->faulty(2));
    r->gpu.job_interrupt(), r->gpu.watch(1, 800), r->gpu.flush(0, Rig::VA, 4096);
    CHECK(r->g.starts.empty());
}

// The hardware goes on between any two register accesses. Each job is reported once, in order, begins at most once, and is Done
// only when it has written its value.
static struct { u64 resets, faults, both, kept, lost, empty, off, given_back; } seen;
static u64 fuzz(unsigned seed, int count) {
    srand(seed);
    auto r = rig();
    struct Want { u32 off, after; int as; bool good; u64 chain; };
    std::vector<Want> want[2];
    std::vector<bool> ok[2] = {{false}, {false}};
    const u32 orders[] = {0, 0, AskSlot, OneVertexJob, Alone, FlushAll};
    r->gpu.set_order(orders[seed % 6]);
    r->g.gap = seed / 6 % 3; // JobState shows nothing during a takeover
    r->g.late_bit = seed / 3 & 1, r->g.late_report = seed & 8, r->g.repeats = seed & 16;
    const int trouble = seed / 2 % 4;
    r->look = [&](const Rig::Entry &e) {
        CHECK(e.number == ok[e.slot].size(), "seed %u: job %u.%u out of order", seed, e.slot, e.number);
        const Want &w = want[e.slot][e.number - 1];
        const bool done = e.status == Done;
        if (done) CHECK(w.good && r->result(w.as, w.off) == e.number, "seed %u: job %u.%u done too early", seed, e.slot, e.number);
        if (done && w.after) CHECK(ok[!e.slot][w.after]);
        CHECK(done || !w.good || trouble, "seed %u: job %u.%u status %x", seed, e.slot, e.number, e.status);
        CHECK(r->g.begun[w.chain] <= 1 && (!done || r->g.begun[w.chain] == 1), "seed %u: job %u.%u began %u times", seed, e.slot, e.number, r->g.begun[w.chain]);
        ok[e.slot].push_back(done);
    };
    r->g.hook = [&](bool, u32, u32) { while (rand() % 4 == 0) r->g.step(rand() % 2); };
    u64 now = 0;
    for (int left = count, idle = 0; left || r->gpu.queued(Fragment) || r->gpu.queued(Vertex); idle++) {
        now++;
        switch (rand() % 6) {
        case 0: case 1: if (left) {
            const Slot s = (Slot)(rand() % 2);
            const u32 n = (u32)want[s].size() + 1, index = n + s * 1000;
            if (r->gpu.queued(s) >= 50) break;
            const int as = rand() % 2, dice = trouble ? rand() % 100 : 50;
            Want w{0x80000 + index * 4, 0, as, dice >= 9, Rig::VA + index * 256};
            unsigned type = G77_JOB_WRITE_VALUE;
            u64 target = Rig::VA + w.off;
            if (dice < 3) type = 99;
            else if (dice < 6) target = Rig::Bad;
            else if (dice < 8) type = trouble > 1 ? Hang : 99;
            else if (dice < 9) type = trouble > 2 ? DeadHang : 99;
            if (rand() % 3 == 0 && want[!s].size()) w.after = (u32)want[!s].size();
            const Job j{.chain = r->chain(as, index, type, n, target), .as = (uint8_t)as, .after_slot = (Slot)!s, .after = w.after};
            want[s].push_back(w);
            CHECK(r->gpu.submit(s, j) == n);
            left--, idle = 0;
        } break;
        case 2: r->g.step(rand() % 2); break;
        case 3: if (r->g.raw) r->gpu.job_interrupt(), idle = 0; break;
        case 4: if (r->g.mmu_raw & r->g.r[0x2008]) r->gpu.mmu_interrupt(), idle = 0; break;
        case 5:
            if (rand() % 20 == 0) CHECK(r->gpu.flush(rand() % 2, Rig::VA + 0xf0000, 4096));
            if (trouble == 3 && rand() % 400 == 0) r->g.mmu_busy = true;
            for (auto &x : r->g.s) // time passes only when a slot hangs, not when the dice leave it alone
                if (idle > 200 && x.active && (x.stuck || x.faulted)) now += 300000;
            r->gpu.watch(now, 500000);
        }
    }
    CHECK(ok[0].size() + ok[1].size() == (size_t)count + 2);
    CHECK(trouble || !r->gpu.resets(), "seed %u", seed);
    seen.resets += r->gpu.resets(), seen.faults += r->faults, seen.off += r->g.began_off, seen.given_back += r->g.starts.size();
    for (auto &[chain, times] : r->g.begun) seen.given_back -= times;
    for (Slot s : {Fragment, Vertex}) {
        const auto &e = r->gpu.ends(s);
        seen.both += e.both, seen.kept += e.kept, seen.lost += e.lost, seen.empty += e.empty;
    }
    return count;
}

int main(int argc, char **argv) {
    const unsigned seeds = argc > 1 ? atoi(argv[1]) : 1200, from = argc > 2 ? atoi(argv[2]) : 0;
    struct { const char *name; void (*run)(); } tests[] = {
        {"stop_hits_nobody_else", stop_hits_nobody_else}, {"wrap", wrap}, {"mixed_spaces", mixed_spaces},
        {"take_back_or_not", take_back_or_not}, {"early_looks", early_looks},
        {"reset_runs_none_twice", reset_runs_none_twice}, {"bus_error", bus_error}, {"flags", flags},
        {"second_ends", second_ends}, {"queue", queue}, {"times", times}};
    go_on = true;
    for (auto &t : tests) {
        const int before = errors;
        t.run();
        if (errors != before) printf("FAILED: %s\n", t.name);
    }
    const int before = errors;
    u64 jobs = 0;
    for (unsigned seed = from; seed < seeds && errors < before + 20; seed++) jobs += fuzz(seed, 300);
    if (errors != before) printf("FAILED: fuzz\n");
    printf("seen: %llu resets, %llu faults, %llu double ends, %llu kept, %llu lost, %llu empty, %llu begun in an address space that was off, %llu taken back\n",
           seen.resets, seen.faults, seen.both, seen.kept, seen.lost, seen.empty, seen.off, seen.given_back);
    printf("extra: %llu jobs in random runs with the hardware moving at every access, %s\n", (unsigned long long)jobs, errors ? "FAILED" : "all as expected");
    return errors != 0;
}

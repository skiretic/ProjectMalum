// SPDX-License-Identifier: MIT
/* Host test of g77_jm.cpp and mt6893_gpu_checks.hpp against a model of the Mali-G77's job manager and MMU. The model
 * is written from the same register description as the driver: it shows that the two agree, not that the description
 * is right. It also breaks the GPU in ways that each check has to notice. */
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "../drivers/experimental/mali-g77/g77_jm.cpp"
#include "mt6893_gpu_checks.hpp"

using namespace g77;
using namespace malum::mt6893_gpu;

static int g_failures = 0;
#define CHECK(cond, ...)                                                                                     \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

#include "g77/model_power.h"

enum class Break {
    None,
    NoReset,
    FirstJobsLost,
    NoWrite,
    NoInterrupt,
    NoFaultReport,
    WrongAddress,
    NoTimestamp,
    OtherGpu,
    MmuStuck,
    FaultStays,
    HardOnly,
    NoL2,
    NoCore,
    NoTiler,
    PartLost
};

struct Memory final : TableMemory {
    static constexpr u64 kBase = 0x140000000;
    std::vector<u64> words = std::vector<u64>(64 * 512);
    unsigned next = 8;
    u64 alloc() override { return next < 64 ? kBase + 4096 * next++ : 0; }
    void free(u64) override {}
    u64 *at(u64 pa) override { return &words[(pa - kBase) / 8]; }
    void clean(u64 *, size_t) override {}
    bool holds(u64 pa) const { return pa >= kBase && (pa - kBase) / 8 < words.size(); }
};

struct Model final : Io {
    Memory &memory;
    Break broken;
    std::map<u32, u32> r;
    struct SlotState {
        bool active = false, waiting = false, faulted = false;
        u64 head = 0;
        u32 status = 0;
    } slot;
    u64 root = 0, clock = 1000000;
    u32 job_raw = 0, job_state = 0, mmu_raw = 0, gpu_raw = 0;
    unsigned resets = 0;
    PowerModel power{clock};

    Model(Memory &m, Break b) : memory(m), broken(b) {
        power.fails = b == Break::NoReset;
        power.soft_fails = b == Break::HardOnly;
        power.never[PowerModel::L2] = b == Break::NoL2;
        power.never[PowerModel::Cores] = b == Break::NoCore ? 0x20 : 0;
        power.never[PowerModel::Tiler] = b == Break::NoTiler;
        if (b == Break::PartLost) power.lose = PowerModel::Tiler;
    }
    void delay_us(u32 us) override { clock += us; }
    u64 now_us() override { return clock; }
    bool line(unsigned i) {
        return i == 0 ? gpu_raw & r[0x28] : i == 1 ? mmu_raw & r[0x2008] : job_raw & r[0x1008];
    }

    u32 read(u32 reg) override {
        power.access(reg);
        switch (reg) {
        case 0x140:
            return power.ready(PowerModel::Cores);
        case 0x150:
            return power.ready(PowerModel::Tiler);
        case 0x160:
            return power.ready(PowerModel::L2);
        case 0x000:
            return broken == Break::OtherGpu ? 0x70930000 : 0x90800010;
        case 0x018:
            return 0xFF;
        case 0x01C:
            return 7;
        case 0x020:
            return gpu_raw | power.event();
        case 0x100:
            return 0x660067;
        case 0x110:
        case 0x120:
            return 1;
        case 0x1000:
            return job_raw;
        case 0x1010:
            return job_state;
        case 0x18A4:
            return slot.status;
        case 0x18E0:
            return slot.waiting;
        case 0x2000:
            return mmu_raw;
        case 0x2428:
            return broken == Break::MmuStuck;
        }
        return r[reg];
    }
    void write(u32 reg, u32 v) override {
        power.access(reg);
        if (reg == 0x030) {
            if (!power.command(v, r[0x28], r[0x1008], r[0x2008])) return;
            r.clear();
            slot = {};
            job_raw = job_state = mmu_raw = 0;
            root = 0;
            gpu_raw = 0;
            ++resets;
        } else if (reg == 0x024) {
            gpu_raw &= ~v;
            power.clear(v);
        } else if (reg == 0x1A0) {
            power.on(PowerModel::L2, v, r[0x304] == 31);
        } else if (reg == 0x180) {
            power.on(PowerModel::Cores, v, r[0xF04] == 1u << 29);
        } else if (reg == 0x190) {
            power.on(PowerModel::Tiler, v, true);
        } else if (reg == 0x1C0 || reg == 0x1D0) {
            power.off(reg == 0x1C0 ? PowerModel::Cores : PowerModel::Tiler);
        } else if (reg == 0x1004) {
            job_raw &= ~v;
            job_state = slot.active << 1 | slot.waiting << 17;
        } else if (reg == 0x2004) {
            mmu_raw &= ~v;
        } else if (reg == 0x18E0) {
            slot.waiting = v == 1;
        } else if (reg == 0x18A0) {
            CHECK(v == 5 || v == 7);
            if (slot.active && !slot.faulted) end(4); /* a waiting access holds the job, as on the device */
        } else if (reg == 0x2418) {
            if (v != 1) return;
            root = (r[0x2430] & 15) == 6 ? r[0x2400] | u64{r[0x2404]} << 32 : 0;
            if (!root && slot.faulted && broken != Break::FaultStays) end(4);
        } else {
            r[reg] = v;
        }
    }
    u32 *translate(u64 va) {
        u64 table = root;
        if (!table) return nullptr;
        for (unsigned level = 0; level < 4; ++level) {
            const u64 e = memory.at(table)[va >> (39 - 9 * level) & 511];
            if (!(e & 1)) return nullptr;
            table = e & 0xFFFFFFFFF000;
        }
        CHECK(memory.holds(table));
        return reinterpret_cast<u32 *>(memory.at(table)) + (va & 0xFFF) / 4;
    }
    void end(u32 status) {
        slot.active = slot.faulted = false;
        slot.status = status;
        job_raw |= status == 1 ? 2u : 0x20000u;
    }
    void fault(u64 va) {
        slot.faulted = true;
        if (broken == Break::NoFaultReport) return;
        if (broken == Break::WrongAddress) va += 0x100000;
        r[0x241C] = 0x2C3;
        r[0x2420] = static_cast<u32>(va);
        r[0x2424] = static_cast<u32>(va >> 32);
        mmu_raw |= 1;
    }
    void step() {
        ++clock;
        if (!slot.active) {
            if (!slot.waiting || job_raw >> 17 & 1) return;
            slot = {.active = true, .head = r[0x18C0] | u64{r[0x18C4]} << 32, .status = 8};
            if (broken == Break::FirstJobsLost || resets < 2) slot.active = false; /* seen on the device */
            return;
        }
        if (slot.faulted) return;
        u32 *job = translate(slot.head);
        if (!job) return fault(slot.head);
        CHECK((job[4] >> 1 & 127) == 2 && !(slot.head & 127) && !job[6] && !job[7]);
        u32 *to = translate(job[8] | u64{job[9]} << 32);
        if (!to) return fault(job[8]);
        if (job[10] == kWriteU32) {
            if (broken != Break::NoWrite) *to = job[12];
        } else {
            CHECK(job[10] == kWriteTimestamp);
            const u64 now = broken == Break::NoTimestamp ? 0 : clock * 13;
            std::memcpy(to, &now, 8);
        }
        job[0] = 1;
        end(1);
    }
};

struct Env {
    Memory memory;
    Model model;
    Gpu *gpu = nullptr;
    bool interrupts = false;
    unsigned taken = 0;
    std::string text;

    explicit Env(Break b) : model(memory, b) {}
    volatile uint32_t *shared() { return reinterpret_cast<volatile uint32_t *>(memory.words.data()); }
    uint64_t shared_phys() const { return Memory::kBase; }
    TableMemory &tables() { return memory; }
    uint64_t now_us() const { return model.clock; }
    template <class F> auto locked(F f) { return f(); }
    void handle() {
        if (model.line(0)) gpu->gpu_interrupt();
        if (model.line(1)) gpu->mmu_interrupt();
        if (model.line(2)) ++taken, gpu->job_interrupt();
    }
    template <class Pred> bool wait(uint32_t us, Pred pred) {
        for (const u64 start = model.clock; model.clock - start < us;) {
            model.step();
            if (interrupts) {
                if (model.broken != Break::NoInterrupt) handle();
            } else {
                if (model.line(1)) gpu->mmu_interrupt();
                gpu->job_interrupt();
            }
            if (pred()) return true;
        }
        return false;
    }
    void counts(uint32_t (&c)[3]) { c[0] = 0, c[1] = 0, c[2] = taken; }
    void log(const char *format, ...) {
        char line[512];
        va_list args;
        va_start(args, format);
        std::vsnprintf(line, sizeof(line), format, args);
        va_end(args);
        text += line;
    }
};

/* The steps as mt6893_gpu.cpp runs them; the last one that passed. */
static int run(Break b, std::string *text = nullptr) {
    static Env *env;
    delete env;
    env = new Env(b);
    alignas(Checks<Env>) static char place[sizeof(Checks<Env>)];
    auto &checks = *reinterpret_cast<Checks<Env> *>(place);
    static Gpu *gpu;
    delete gpu;
    env->gpu = gpu = new Gpu(env->model, checks);
    new (place) Checks<Env>(*env, *gpu);
    const int passed = [&] {
        if (!checks.reset()) return 2;
        if (!checks.jobs(16) || !checks.timestamp()) return 3;
        env->interrupts = true;
        if (!checks.jobs(200) || env->taken < 100) return 4;
        if (!checks.fault() || !checks.jobs(16)) return 5;
        for (int i = 0; i < 10; ++i)
            if (!checks.reset() || !checks.jobs(2)) return 5;
        if (!checks.reset_after_fault()) return 5;
        return 6;
    }();
    if (text) *text = env->text;
    return passed;
}

int main() {
    std::string text;
    CHECK(run(Break::None, &text) == 6);
    const auto count = [&](const char *what) {
        int n = 0;
        for (size_t at = 0; (at = text.find(what, at)) != std::string::npos; ++at)
            ++n;
        return n;
    };
    /* the start's two, once, and the one on purpose at the end */
    CHECK(count("first reset: soft, us: reset 24, settling 0, L2 12, cores 10, tiler 6;") == 1);
    CHECK(count("last reset: soft, us: reset 24, settling 0, L2 12, cores 10, tiler 6;") == 2);
    if (g_failures) std::fputs(text.c_str(), stderr);
    const struct {
        Break what;
        int last;
    } broken[] = {{Break::NoReset, 2},       {Break::OtherGpu, 2},      {Break::MmuStuck, 2},
                  {Break::FirstJobsLost, 3}, {Break::NoWrite, 3},       {Break::NoTimestamp, 6},
                  {Break::NoInterrupt, 4},   {Break::NoFaultReport, 5}, {Break::WrongAddress, 5},
                  {Break::FaultStays, 5},    {Break::HardOnly, 6},      {Break::NoL2, 2},
                  {Break::NoCore, 2},        {Break::NoTiler, 2},       {Break::PartLost, 2}};
    for (const auto &b : broken) {
        const int last = run(b.what, &text);
        if (last != b.last)
            std::fprintf(stderr, "break %d: step %d\n%s", static_cast<int>(b.what), last, text.c_str());
        CHECK(last == b.last);
        CHECK(text.find("FAILED") != std::string::npos || b.what == Break::NoTimestamp ||
              b.what == Break::HardOnly);
        const struct {
            Break what;
            const char *says;
        } lines[] = {{Break::NoReset, "HARD, us: reset 10000, settling 0, L2 0, cores 0, tiler 0;"},
                     {Break::HardOnly, "HARD, us: reset 42, settling 0, L2 12,"},
                     {Break::NoReset, "FAILED: no reset, register 0x20 reads 0"},
                     {Break::NoL2, "FAILED: L2, register 0x160 reads 0"},
                     {Break::NoCore, "FAILED: cores, register 0x140 reads 0x660047"},
                     {Break::NoTiler, "FAILED: tiler, register 0x150 reads 0"},
                     {Break::PartLost, "FAILED: a part went off again, register 0x150 reads 0"}};
        for (const auto &l : lines)
            CHECK(l.what != b.what || text.find(l.says) != std::string::npos);
        /* the step goes on as far as the reset, and says that it frees the slot */
        if (b.what == Break::FaultStays || b.what == Break::NoFaultReport) {
            CHECK(text.find("the watch: 1 resets, GPU answers, the slot is FREE") != std::string::npos);
            CHECK(text.find("jobs after that: good") != std::string::npos);
        }
    }
    if (!g_failures) std::puts("mt6893_gpu_checks: passed");
    return g_failures != 0;
}

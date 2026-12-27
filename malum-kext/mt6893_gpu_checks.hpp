#pragma once
/* The checks behind malum_gpu=3 to 6: reset, a job, its interrupt, and recovery from a page fault. The same code runs
 * on the device (mt6893_gpu.cpp) and against a model of the job manager (tests/mt6893_gpu_checks_test.cpp).
 *
 * Env: uint32_t *shared() and uint64_t shared_phys(), kSharedBytes of uncached zeroed memory; g77::TableMemory
 * &tables(); template <class F> auto locked(F) against the interrupt handlers; bool wait(uint32_t us, Pred) that handles
 * what the GPU reports itself while the interrupts are off; void log(const char *, ...) and uint64_t now_us(). */

#include "g77_jm.hpp"

namespace malum::mt6893_gpu {

inline constexpr uint32_t kSharedBytes = 0x4000;
inline constexpr uint64_t kSharedVa = 0x10000000, kUnmappedVa = 0x10200000;

/* A job of one write, 32 words, aligned to 128 bytes (Mesa's v9 descriptors, "Write Value Job"). */
enum : uint32_t { kWriteTimestamp = 2, kWriteU32 = 6 };
inline void write_value_job(volatile uint32_t *job, uint32_t what, uint64_t address,
                            uint32_t value) noexcept {
    for (uint32_t i = 0; i < 32; ++i)
        job[i] = 0;
    job[4] = 2u << 1 | 1u << 16; /* write value, number 1 of its chain */
    job[8] = static_cast<uint32_t>(address);
    job[9] = static_cast<uint32_t>(address >> 32);
    job[10] = what;
    job[12] = value;
}

template <class Env> class Checks final : public g77::Events {
  public:
    constexpr Checks(Env &env, g77::Gpu &gpu) : env_(env), gpu_(gpu) {}

    bool reset() noexcept {
        const g77::Gpu::Error e = env_.locked([&] { return gpu_.start(); });
        const g77::Info &i = gpu_.info();
        env_.log("GPU %#x, MMU %#x, address spaces %#x, slots %#x, L2 %#x, cores %#x, tiler %#x\n", i.id,
                 i.mmu_features, i.as_present, i.js_present, i.l2, i.shader, i.tiler);
        if (e != g77::Gpu::Error::None) {
            constexpr const char *kNames[] = {"none",      "another GPU", "no reset", "L2 off",
                                              "cores off", "tiler off",   "MMU",      "halted"};
            env_.log("reset FAILED: %s\n", kNames[static_cast<unsigned>(e)]);
            return false;
        }
        if (!table_.root()) {
            if (!table_.init(env_.tables()) ||
                !table_.map(kSharedVa, env_.shared_phys(), kSharedBytes, g77::MapWrite | g77::MapUncached)) {
                env_.log("reset FAILED: no memory for the page table\n");
                return false;
            }
        }
        if (!env_.locked([&] { return gpu_.bind(0, table_); })) {
            env_.log("reset FAILED: the MMU does not answer\n");
            return false;
        }
        return true;
    }

    /* `count` jobs, two in the hardware at a time. */
    bool jobs(uint32_t count) noexcept {
        for (uint32_t done = 0; done < count; done += 2) {
            const uint32_t value = 0x6893A000 + done;
            env_.shared()[target(0)] = 0;
            env_.shared()[target(1)] = 0;
            write_value_job(env_.shared(), kWriteU32, kSharedVa + target(0) * 4, value);
            write_value_job(env_.shared() + 32, kWriteU32, kSharedVa + target(1) * 4, value + 1);
            const uint32_t first = submit(kSharedVa), second = submit(kSharedVa + 128);
            if (!ended(second, "job") || !good(first, 0, value) || !good(second, 1, value + 1)) return false;
        }
        return true;
    }

    /* Only the end of the two jobs counts. The chip's time source for the GPU may be off: the device showed 0 on
     * 2026-12-27, after 16 good jobs. Drawing does not need it. */
    bool timestamp() noexcept {
        uint32_t status = 0;
        uint64_t stamp[2] = {}, at[2] = {};
        for (uint32_t i = 0; i < 2; ++i) {
            volatile uint32_t *to = env_.shared() + target(0);
            to[0] = 0;
            to[1] = 0;
            write_value_job(env_.shared(), kWriteTimestamp, kSharedVa + target(0) * 4, 0);
            const uint32_t n = submit(kSharedVa);
            if (!ended(n, "time stamp")) return false;
            at[i] = env_.now_us();
            status = env_.locked([&] { return status_of(n); });
            stamp[i] = to[0] | uint64_t{to[1]} << 32;
            if (!i) (void)env_.wait(20000, [] { return false; });
        }
        const uint64_t ticks = stamp[1] - stamp[0], us = at[1] - at[0];
        env_.log("time stamp %#llx, %llu ticks in %llu us, job status %#x%s\n", stamp[0], ticks, us, status,
                 stamp[0] && ticks ? "" : ": it does not run, which does no harm");
        return true;
    }

    /* A write to an address without memory, with a good job behind it in the hardware. */
    bool fault() noexcept {
        const uint32_t before = faults_;
        env_.shared()[target(1)] = 0;
        write_value_job(env_.shared(), kWriteU32, kUnmappedVa + 0x40, 1);
        write_value_job(env_.shared() + 32, kWriteU32, kSharedVa + target(1) * 4, 0x600D);
        const uint32_t bad = submit(kSharedVa), next = submit(kSharedVa + 128);
        if (!ended(next, "job after the fault")) return false;
        const uint32_t status = env_.locked([&] { return status_of(bad); });
        env_.log("fault: job status %#x, %u MMU reports, the last %#x at %#llx\n", status, faults_ - before,
                 fault_status_, fault_address_);
        if (status == g77::Done || faults_ == before || fault_address_ >> 12 != kUnmappedVa >> 12) {
            env_.log("fault FAILED: expected a failed job and a report at %#llx\n", kUnmappedVa);
            return false;
        }
        return good(next, 1, 0x600D);
    }

    void job_finished(g77::Slot, uint32_t number, void *, uint32_t status) override {
        statuses_[number % kStatuses] = status;
        numbers_[number % kStatuses] = number;
        __atomic_store_n(&last_, number, __ATOMIC_RELEASE);
    }
    void mmu_fault(unsigned, uint32_t status, uint64_t address) override {
        ++faults_;
        fault_status_ = status;
        fault_address_ = address;
    }

  private:
    static constexpr uint32_t kStatuses = 16;
    static constexpr uint32_t target(uint32_t i) noexcept { return 0x2000 / 4 + i * 16; }

    uint32_t submit(uint64_t chain) noexcept {
        g77::Job job;
        job.chain = chain;
        return env_.locked([&] { return gpu_.submit(g77::Vertex, job); });
    }
    uint32_t status_of(uint32_t number) const noexcept {
        return numbers_[number % kStatuses] == number ? statuses_[number % kStatuses] : 0;
    }
    bool ended(uint32_t number, const char *what) noexcept {
        const auto over = [&] {
            return static_cast<int32_t>(__atomic_load_n(&last_, __ATOMIC_ACQUIRE) - number) >= 0;
        };
        if (number && env_.wait(500000, over)) return true;
        env_.log("%s FAILED: number %u did not end, the last one that did is %u, job words %#x %#x %#x\n",
                 what, number, last_, env_.shared()[0], env_.shared()[2], env_.shared()[32]);
        return false;
    }
    bool good(uint32_t number, uint32_t index, uint32_t value) noexcept {
        const uint32_t status = env_.locked([&] { return status_of(number); });
        const uint32_t got = env_.shared()[target(index)], word = env_.shared()[index * 32];
        if (status == g77::Done && got == value && word == g77::Done) return true;
        env_.log("job %u FAILED: status %#x, word in memory %#x, wrote %#x instead of %#x\n", number, status,
                 word, got, value);
        return false;
    }

    Env &env_;
    g77::Gpu &gpu_;
    g77::PageTable table_;
    uint32_t statuses_[kStatuses] = {}, numbers_[kStatuses] = {};
    uint32_t last_ = 0, faults_ = 0, fault_status_ = 0;
    uint64_t fault_address_ = 0;
};

} // namespace malum::mt6893_gpu

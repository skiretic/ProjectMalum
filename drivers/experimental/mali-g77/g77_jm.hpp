// SPDX-License-Identifier: MIT
// Job manager and MMU of the Mali-G77 behind three small interfaces, so that the same code runs in a kext
// and against the model in jm_test.cpp. No allocation, no locks: the caller serialises the calls (in the
// kext: a spin lock that the interrupt handler takes too).
// Where the hardware facts come from: g77_jm.cpp.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "g77_reset.hpp"

namespace g77 {
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;

struct Io {
    virtual u32 read(u32 reg) = 0;
    virtual void write(u32 reg, u32 value) = 0;
    virtual void delay_us(u32 us) = 0;
    virtual u64 now_us() { return 0; } // for reports only

  protected:
    ~Io() = default;
};

// Page tables: AArch64, 4 KiB granule, 4 levels, 48-bit GPU addresses.
struct TableMemory {
    virtual u64 alloc() = 0; // physical address of a zeroed 4 KiB page, 0 = none left
    virtual void free(u64 pa) = 0;
    virtual u64 *at(u64 pa) = 0;
    virtual void clean(u64 *entry, size_t count) = 0; // to memory: the GPU does not snoop

  protected:
    ~TableMemory() = default;
};
enum : u32 { MapWrite = 1, MapExecute = 2, MapUncached = 4 };

class PageTable {
  public:
    bool init(TableMemory &memory);
    void destroy();
    // 4 KiB units; 2 MiB blocks where both addresses allow it. On failure nothing stays mapped.
    bool map(u64 va, u64 pa, u64 size, u32 flags);
    void unmap(u64 va, u64 size); // the caller flushes the GPU before it reuses the pages
    u64 root() const { return root_; }

  private:
    u64 *entry(u64 va, unsigned level, bool create);
    void drop(u64 table, unsigned level);
    TableMemory *memory_ = nullptr;
    u64 root_ = 0;
};

enum Slot : unsigned { Fragment = 0, Vertex = 1, Slots = 2 }; // Vertex: vertex, tiler and compute chains
enum : u32 {
    Done = 1,
    Stopped = 3,
    Terminated = 4,
    Lost = 5,
    Active = 8
}; // job status; from 0x40 on a fault. Lost: ended by a reset that another job caused
constexpr bool is_fault(u32 status) {
    return status >= 0x40;
}

struct Job {
    u64 chain = 0;
    uint8_t as = 0;
    bool keep_caches_before = false,
         keep_caches_after = false; // only between jobs that share no memory with the CPU
    u32 flush_id = 0;               // latest_flush_id() from when the CPU last wrote the job's memory
    Slot after_slot = Fragment;
    u32 after = 0;           // a number that submit() returned for after_slot; 0 = none
    bool only_order = false; // starts even if that one has failed; otherwise it fails too
    bool brief = false;      // may run only for a quarter of watch()'s limit: others wait for it
    void *cookie = nullptr;
};

struct Events {
    virtual void job_finished(Slot slot, u32 number, void *cookie, u32 status) = 0; // must not call Gpu
    virtual void mmu_fault(unsigned as, u32 status, u64 address) = 0;

  protected:
    ~Events() = default;
};

struct Info {
    u32 id, mmu_features, as_present, js_present, l2, shader, tiler;
};

// Ways to rule out a cause of missing parts in pictures (boot argument malum_gpu_order). 0: as always.
enum Order : u32 {
    OneVertexJob = 1, // the vertex slot holds one job, not two
    VertexWaits =
        2,       // a vertex job starts only after the fragment jobs that were sent before (g77_service.cpp)
    AskSlot = 4, // no effect any more: the slot's registers always say if the second of two jobs has ended
    ClockWhenIdle = 8, // the clock changes only while no job is in the hardware (mt6893_gpu.cpp)
    FlushAll =
        16, // Alone, and before each job all of its address space is flushed from the MMU and the GPU's caches
    Alone = 32, // a job starts only when no other is in the hardware: what FlushAll does without its flush
    NoPriority = 64,       // jobs with thread priority 0, not 8
    PriorityInTurns = 128, // NoPriority changes with every load report (mt6893_gpu_client.cpp)
};

class Gpu {
  public:
    static constexpr unsigned Queue = 64;
    enum class Error { None, WrongGpu, Reset, L2, Shader, Tiler, Mmu, Halted, NoParts, LostAgain };

    constexpr Gpu(Io &io, Events &events) : io_(io), events_(events) {}

    // Power, clock and MFG islands are up. Leaves the interrupts on.
    Error start();
    void stop(); // cores off; L2 stays on (erratum GPU2017-1336)
    // Whatever runs: ends every access to memory with a reset, and every job. Nothing starts afterwards, not even by
    // start(). False: no reset came, so the GPU may still write.
    bool halt();
    void ignore_faults();                   // for tests: page faults are not answered until the next reset
    void allow_start() { halted_ = false; } // after halt(), for tests
    const Info &info() const { return info_; }

    bool bind(unsigned as, const PageTable &table);
    bool unbind(unsigned as);
    // Another table, 0 for none, without a flush: the caller has flushed all of the old one, and none of its jobs is queued.
    // False: the MMU did not answer. The old one stays, and watch() resets the GPU.
    bool assign(unsigned as, u64 root);
    // After any change of a mapping; new_only: nothing was mapped there before. If the MMU does not answer, the jobs of the
    // address space are stopped, and then the GPU is reset. True: no old translation is left, and no access that used one.
    // False: the GPU did not reset (stuck()), and whatever it could reach must never be used for anything else.
    bool flush(unsigned as, u64 va, u64 size, bool new_only = false);
    // The same in pieces, so that the caller's lock is free while the MMU takes its time: start, then run until it no longer
    // waits, late(false) after FlushPatience and late(true) after as long again. One flush at a time.
    enum class Flush { Done, Waits, Stuck };
    static constexpr u32 FlushPatience = 10000; // us
    void flush_start(unsigned as, u64 va, u64 size, bool new_only);
    Flush flush_run(u32 wait_us); // waits so long at most for each of its commands
    void flush_late(bool again);

    u32 latest_flush_id() { return io_.read(0x38); }
    u32 submit(Slot slot, const Job &job); // the job's number, 0 = not taken
    unsigned queued(Slot slot) const;      // jobs taken and not yet reported, those in the hardware included
    bool active(Slot slot) const; // is one of them in the hardware, as far as is known without asking it
    void hold(bool on);           // on: nothing new goes into the hardware; what is there goes on
    bool idle();                  // nothing in the hardware, by our books and by the registers

    void set_order(u32 order) { order_ = order; }
    u32 order() const { return order_; }
    struct Flushes {
        u32 done,
            given_up; // given_up: the MMU did not answer, so watch() resets the GPU. After MostGivenUp no more are tried
        u64 longest_us;
    };
    static constexpr u32 MostGivenUp = 3;
    const Flushes &flushes() const { return flushes_; }
    // The shader cores and the tiler off; the L2 stays on (erratum GPU2017-1336), so the MMU and its flushes work. False: something
    // is queued, held or being repaired, or the cores did not react; everything is as before. Jobs that come wait for get_up().
    bool lie_down();
    // Before the next job. If the cores do not come, watch() resets the GPU, and the jobs run after that.
    void get_up();
    bool lies() const { return lies_; }
    void clock_is(u32 khz) { clock_khz_ = khz, clock_at_ = io_.now_us(); } // for Early; 0: not known

    void job_interrupt(); // also without an interrupt: it looks for itself
    void mmu_interrupt();
    void gpu_interrupt();
    // The only call with a clock, about every 10 ms while there is work. A job that runs longer than limit_us (brief: a quarter)
    // is stopped; if it does not react within an eighth, the GPU is reset.
    void watch(u64 now_us, u64 limit_us);
    bool dead() const { return dead_; }
    bool stuck() const { return stuck_; }
    u32 resets() const { return resets_; }
    // What a reset and the power-up after it came to, and how long each wait took. power stays empty if there was none.
    struct BringUp {
        bring_up::Result reset{}, power{};
    };
    const BringUp &first_bring_up() const { return first_; } // of the two in the last start()
    const BringUp &last_bring_up() const { return last_; }
    // Is a job ever taken for done while it still runs? Then its own interrupt comes later and finds nothing to end.
    struct Ends {
        u32 both = 0; // interrupts that ended two jobs of a slot at once, as JobState says
        u32 empty =
            0; // that ended none. 0 rules it out; a job that ends between the clear and the read of JobState gives one, too
        u32 early =
            0; // of 'both': in one of three looks the slot's registers say that the second job had not ended
        u32 kept = 0;  // of 'early': the last look says so, too, and it was not taken for done
        u32 lost = 0;  // of 'kept': it ended without an interrupt, so watch() ended it. Must stay 0
        u64 both_at = 0, longest_us = 0; // from a 'both' to the next 'empty'
    };
    const Ends &ends(Slot slot) const { return ends_[slot]; }
    struct Sample {
        u32 status, head, config, next;
    };
    struct Early { // the last one
        Slot slot;
        u32 number, first_chain, chain, clock_khz, looks;
        u64 clock_us; // since the clock was changed
        Sample at[3]; // 0, 1 and 3 us after the interrupt was cleared
    };
    const Early &last_early() const { return early_; }
    struct Look {
        u32 mmu_raw, mmu_masked, mmu_mask, job_raw, job_state, gpu_raw, as_status, fault_status, config;
        u64 fault_address;
        struct {
            u32 status, head, config, command_next;
        } slot[Slots];
    };
    Look look(unsigned as);
    const Look &fault_look(unsigned after) const {
        return fault_looks_[after];
    } // of the last fault: before and after the answer

  private:
    void start_ready();
    void stop_space(unsigned as);
    bool holds_space(unsigned as) const;
    bool no_jobs() const;
    bool none_in_hardware() const;
    void end_everything();
    void recover();
    void look_at_slots(Look &l);

    // The books of a slot. Written from a specification of the hardware and of what the driver needs.
    struct Entry {
        Job job;
        u32 number;
    };
    // How far the watch is with a job in the hardware
    enum class Phase : uint8_t { Fresh, Runs, Told, Stopping }; // not seen yet; timed; stop sent; stop timed
    struct Flight {
        u64 since = 0;
        Phase phase = Phase::Fresh;
        bool kept = false, // JobState said that it had ended, the slot did not
            quiet = false; // kept, and the last watch() found nothing of it
        bool told() const { return phase >= Phase::Told; }
    };
    struct Line {
        Entry ring[Queue] = {};
        unsigned first = 0, count = 0; // jobs not reported yet, in the order of their numbers
        unsigned placed = 0;           // so many of them, from the first on, are in the hardware
        u32 last = 0;                  // the last number given
        u64 good = ~0ull;              // results of the last 64 reported jobs, the newest in bit 0
        Flight flight[2] = {};         // by mark
        // The mark tells the two jobs in a slot apart: neighbors in the ring differ, as Queue is even.
        unsigned mark(unsigned i) const { return (first + i) % 2; }
        const Entry &at(unsigned i) const { return ring[(first + i) % Queue]; }
        Flight &fly(unsigned i) { return flight[mark(i)]; }
    };
    static_assert(Queue % 2 == 0);
    enum class Before { Waits, Good, Bad };
    Before before(const Job &job) const;
    bool advance(Slot slot);
    void place(Slot slot);
    void finish(Slot slot, u32 status);
    void take_ends();
    void take_failure(Slot slot, u32 bits);
    void take_success(Slot slot, u32 bits);
    bool second_ended(Slot slot);
    void note_empty(Slot slot);
    void take_back(Slot slot);
    void order_stop(Slot slot, unsigned i);
    void end_kept(Slot slot);
    Sample sample(Slot slot);

    bool may_start_alone(unsigned as); // kept; you call it (1.5)
    bool poll(u32 reg, u32 mask, u32 value, u32 timeout_us);
    bool command(unsigned as, u32 op);
    void switch_off(unsigned as);
    void switch_on();
    void configure(unsigned as, u64 table);
    void region(unsigned as, u64 region);
    void report(unsigned as);
    bool reset();
    Error reset_and_power();
    bool cores_on();
    bool program(unsigned as);

    struct {
        u64 region;
        u32 command, resets;
        unsigned as, step;
        bool active, update_due;
    } flush_{};
    BringUp first_{}, last_{};
    Look fault_looks_[2] = {};
    Ends ends_[Slots];
    Flushes flushes_{};
    Early early_{};
    u32 order_ = 0, clock_khz_ = 0;
    u64 clock_at_ = 0;
    bool held_ = false, lies_ = false;
    Io &io_;
    Events &events_;
    Info info_{};
    Line lines_[Slots] = {};
    u64 roots_[16] = {};
    u32 resets_ = 0;
    u32 fault_mask_ = ~0u; // what MmuMask holds while the GPU runs
    u32 off_ = 0;          // bit n: address space n is switched off after a fault
    bool hung_ = false;    // the MMU does not take commands: watch() resets
    bool dead_ = true;
    bool stuck_ = false;  // a reset did not come: what ran may still run
    bool halted_ = false; // for good
};
} // namespace g77

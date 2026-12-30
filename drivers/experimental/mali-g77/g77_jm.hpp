// Job manager and MMU of the Mali-G77 behind three small interfaces, so that the same code runs in a kext
// and against the model in jm_test.cpp. No allocation, no locks: the caller serialises the calls (in the
// kext: a spin lock that the interrupt handler takes too).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace g77 {
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;

struct Io {
    virtual u32 read(u32 reg) = 0;
    virtual void write(u32 reg, u32 value) = 0;
    virtual void delay_us(u32 us) = 0;
    virtual u64 now_us() { return 0; } // for Gpu::Ends only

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
    AskSlot = 4, // the slot's registers, not JobState alone, say that the second of two jobs has ended
    ClockWhenIdle = 8, // the clock changes only while no job is in the hardware (mt6893_gpu.cpp)
    FlushAll =
        16, // Alone, and before each job all of its address space is flushed from the MMU and the GPU's caches
    Alone = 32, // a job starts only when no other is in the hardware: what FlushAll does without its flush
};

class Gpu {
  public:
    static constexpr unsigned Queue = 64;
    enum class Error { None, WrongGpu, Reset, L2, Shader, Tiler, Mmu, Halted };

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
    u32 submit(Slot slot, const Job &job); // the job's number, 0 = queue full
    unsigned queued(Slot slot) const { return slots_[slot].count; }
    bool active(Slot slot) const { return slots_[slot].running != 0; } // as far as the interrupts have told

    void set_order(u32 order) { order_ = order; }
    u32 order() const { return order_; }
    struct Flushes {
        u32 done,
            given_up; // given_up: the MMU did not answer, so watch() resets the GPU. After MostGivenUp no more are tried
        u64 longest_us;
    };
    static constexpr u32 MostGivenUp = 3;
    const Flushes &flushes() const { return flushes_; }
    // Nothing new goes into the hardware while it is held; what is there goes on. Then idle() comes true.
    void hold(bool on) {
        held_ = on;
        if (!on && !dead_) fill();
    }
    bool idle();                                                           // by the registers, too
    // The shader cores and the tiler off; the L2 stays on (erratum GPU2017-1336), so the MMU and its flushes work. False: something
    // is queued, held or being repaired, or the cores did not react; everything is as before. Jobs that come wait for get_up().
    bool lie_down();
    // Before the next job. If the cores do not come, watch() resets the GPU, and the jobs run after that.
    void get_up();
    bool lies() const { return lies_; }
    void clock_is(u32 khz) { clock_khz_ = khz, clock_at_ = io_.now_us(); } // for Early; 0: not known

    void job_interrupt();
    void mmu_interrupt();
    void gpu_interrupt();
    // Once in a while with a clock: ends jobs that run longer than limit, resets a GPU that does not react.
    void watch(u64 now_us, u64 limit_us);
    bool dead() const { return dead_; }
    bool stuck() const { return stuck_; }
    u32 resets() const { return resets_; }
    // Is a job ever taken for done while it still runs? Then its own interrupt comes later and finds nothing to end.
    struct Ends {
        u32 both = 0; // interrupts that ended two jobs of a slot at once, as JobState says
        u32 empty =
            0; // that ended none. 0 rules it out; a job that ends between the clear and the read of JobState gives one, too
        u32 early = 0; // of 'both': the slot's registers say that the second job had not ended
        u32 kept = 0;  // of 'early', with AskSlot: it was not taken for done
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
    struct Queued {
        Job job;
        u32 number = 0;
    };
    struct State {
        Queued ring[Queue];
        unsigned head = 0, count = 0; // the first 'running' of them are in the hardware
        unsigned running = 0;
        u32 next_number = 1, finished = 0; // numbers complete in order
        u64 failed = 0;                    // bit n: job 'finished - n' failed
        u32 watched = 0;
        u64 since_us = 0;
        bool stopping = false;
        bool unsure = false;       // the last job in the hardware was kept against JobState
        unsigned nothing_seen = 0; // calls of watch() in a row
    };
    bool second_runs(unsigned slot);
    bool may_start_alone(unsigned as);
    bool has_ended(const State &s, const Sample &x) const;
    Sample sample(unsigned slot);
    bool poll(u32 reg, u32 mask, u32 value, u32 timeout_us);
    bool command(unsigned as, u32 op);
    void switch_off(unsigned as);
    void switch_on();
    void configure(unsigned as, u64 table);
    void region(unsigned as, u64 region);
    void report(unsigned as);
    void stop_jobs(unsigned as);
    bool reset();
    void end_all();
    void fill();
    void finish(Slot slot, u32 status);
    Error reset_and_power();
    void recover();
    bool cores_on();
    bool program(unsigned as);

    struct {
        u64 region;
        u32 command, resets;
        unsigned as, step;
        bool active, update_due;
    } flush_{};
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
    State slots_[Slots];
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

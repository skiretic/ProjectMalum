// Buffers and the job queue behind the plug-in's requests (malum-kext/v3d_jobs.h), on top of g77_jm. The
// requests and their records are those of the V3D driver: a render job names its first draw job in bcl_start
// and its fragment job in rcl_start. Portable: the kext and the host tests supply Platform.
// The caller serialises all calls with a lock that may sleep. The hardware and what its interrupts write are behind
// a second one, a spin lock: Platform's, which the service takes for a moment at a time, never around the
// allocation or cache maintenance of a buffer. The interrupt handler holds it when it calls Gpu.
#pragma once
#include "g77_jm.hpp"
#include "v3d_jobs.h"

namespace g77 {
struct Pages { // wired memory
    void *object = nullptr;
    u64 bytes = 0;
    bool cpu_mapped = false; // a cacheable mapping exists: the caches need care
};
struct Platform : TableMemory {
    virtual bool allocate(u64 bytes, Pages &out) = 0; // zeroed, and clean in memory
    virtual void release(const Pages &p) = 0;
    virtual u64 segment(const Pages &p, u64 offset,
                        u64 *bytes) = 0; // physical address, and how far it goes on
    virtual void clean_invalidate(const Pages &p, u64 offset, u64 bytes) = 0;
    virtual void lock_gpu() = 0;
    virtual void unlock_gpu() = 0;
    virtual void sleep_ms() = 0; // about one, without the spin lock

  protected:
    ~Platform() = default;
};

enum class Result { Ok, BadArgument, NotFound, NoMemory, Busy, Offline, Unsupported };

class Service : public Events {
  public:
    static constexpr u32 Buffers = 4096, Depth = 48;

    Service(Gpu &gpu, Platform &platform) : gpu_(gpu), platform_(platform) {}
    bool start(); // the GPU has started
    void stop();

    Result create(u64 bytes, u64 owner, u32 &handle, u32 &va);
    // Memory of somebody else (a surface). Offline: the GPU may still reach it, so it must never be given back.
    Result adopt(const Pages &pages, u64 owner, u32 &handle, u32 &va);
    Result destroy(u32 handle, u64 owner);
    void owner_gone(u64 owner);
    Result sync(u32 handle, u64 owner, u64 va, u64 bytes); // bytes 0: all of it
    Pages *pages(u32 handle, u64 owner);                   // to map it
    u32 buffers() const { return live_; }
    u32 lost() const { return lost_; } // buffers whose memory is kept for good, because the GPU did not reset

    Result submit(const MalumQueuedCl &job, u64 owner, u64 &number);
    Result submit(const MalumQueuedCsd &job, u64 owner,
                  u64 &number); // cfg[0]: the first job of a compute chain

    struct Status {
        u64 submitted, completed, failed_last;
        bool done, failed;
    };
    Status status(u64 number) const; // done: that job has ended
    struct Failure {
        u64 number;
        u32 reason, status;
        u64 address;
        bool has_address;
    };
    bool failure(u64 number, Failure &out) const;

    // From a thread after an interrupt, and before status() is asked: hands the memory of ended jobs back to the
    // CPU, frees what was released meanwhile, and counts the jobs as completed, in order.
    void collect();
    bool work_to_collect() const;
    bool busy() const { return completed_ < submitted_; }
    u64 failed() const { return failed_; } // jobs since the start

    // Events, from Gpu's calls, so under the spin lock and also in the interrupt: they only take notes
    void job_finished(Slot slot, u32 number, void *cookie, u32 status) override;
    void mmu_fault(unsigned as, u32 status, u64 address) override;

  private:
    struct GpuLock {
        Platform &p;
        explicit GpuLock(Platform &platform) : p(platform) { p.lock_gpu(); }
        ~GpuLock() { p.unlock_gpu(); }
        GpuLock(const GpuLock &) = delete;
    };
    bool flush(u64 va, u64 bytes, bool new_only = false); // false: the GPU may still reach the memory
    struct Buffer {
        Pages pages;
        u64 owner;
        u32 va;
        u32 uses;
        bool live, dying, adopted, mapped;
    };
    struct Work {
        u64 number;
        u32 count, handles[MALUM_JOB_BUFFERS], left; // left: hardware jobs that have not ended
        u32 status;
        bool sync, marks_reads;
    };
    Result insert(const Pages &pages, u64 owner, bool adopted, u32 &handle, u32 &va);
    void remove(u32 index);
    Buffer *find(u32 handle, u64 owner);
    u32 place(u64 bytes) const;
    Result begin(const u32 *handles, u32 count, u32 flags, u64 owner, Work *&w);
    void finish(Work &w);

    Gpu &gpu_;
    Platform &platform_;
    PageTable table_;
    Buffer buffers_[Buffers] = {};
    u16 order_[Buffers] = {}; // live buffers by address
    u32 live_ = 0, lost_ = 0;
    Work work_[Depth] = {}; // work number n is in entry n % Depth
    u32 last_[Slots] = {}; // what submit() of the GPU returned: the slots do not wait for one another by themselves
    u64 submitted_ = 0, completed_ = 0, failed_last_ = 0, failed_ = 0;
    u64 fault_address_ = 0; // from here on: under the spin lock, as is Work's left and status
    bool fault_seen_ = false;
    Failure failures_[8] = {};
    u32 failure_next_ = 0;
};
} // namespace g77

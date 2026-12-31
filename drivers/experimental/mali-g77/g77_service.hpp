// SPDX-License-Identifier: MIT
// Buffers and the job queue behind the plug-in's requests (drivers/v3d71/v3d_jobs.h), on top of g77_jm. The
// requests and their records are those of the V3D driver: a render job names its first draw job in bcl_start
// and its fragment job in rcl_start. Portable: the kext and the host tests supply Platform.
// The caller serialises all calls with a lock that may sleep. The hardware and what its interrupts write are behind
// a second one, a spin lock: Platform's, which the service takes for a moment at a time, never around the
// allocation or cache maintenance of a buffer. The interrupt handler holds it when it calls Gpu.
//
// Every owner has a GPU address space of its own: it cannot reach another one's memory, and its faults end only its own jobs.
// The hardware has 8 at a time. An owner gets one with its first job; the one that has been idle longest gives its own back.
// The desktop's owner keeps address space 0, and room in the queue and among the buffers.
#pragma once
#include "g77_jm.hpp"
#include "v3d_jobs.h"

namespace g77 {
struct Pages { // wired memory
    void *object = nullptr;
    u64 bytes = 0;
    bool cpu_mapped = false;       // a cacheable mapping exists: the caches need care
    const void *surface = nullptr; // whose memory it is, if it is a surface's: the same one, the same memory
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
    static constexpr u32 Buffers = 8192, Depth = 48, Spaces = 64;
    static constexpr u32 Desktops = 8; // each client of WindowServer, and the job that turns its pictures
    // What others leave to the desktop, and how many jobs one of them can have waiting.
    static constexpr u32 DesktopBuffers = 2048, OtherTables = 1024 /* table pages */, DesktopDepth = 16,
                         OwnerDepth = 16;
    // An owner with so many buffers or more leaves as many to the others: one that takes all it can get must not
    // end the rest.
    static constexpr u32 OthersBuffers = 1024;
    static constexpr u32 OwnerFailures =
        8; // an owner with so many failed jobs gets no more; the desktop's are counted only

    Service(Gpu &gpu, Platform &platform) : gpu_(gpu), platform_(platform) {}
    // Unmapped memory between buffers: a shader that runs past the end faults instead of reading the next one. Tests take more.
    u32 guard = 4096;
    bool start(); // the GPU has started
    void stop();
    void desktop(u64 owner); // before its first buffer

    // kind: what the program calls it (malum_buffer_kind), only for the log. 0: it has not said.
    Result create(u64 bytes, u64 owner, u32 &handle, u32 &va, u64 kind = 0);
    // Memory of somebody else (a surface). Offline: the GPU may still reach it, so it must never be given back.
    Result adopt(const Pages &pages, u64 owner, u32 &handle, u32 &va);
    Result destroy(u32 handle, u64 owner);
    void owner_gone(u64 owner);
    Result sync(u32 handle, u64 owner, u64 va, u64 bytes); // bytes 0: all of it
    Pages *pages(u32 handle, u64 owner);                   // to map it
    u32 buffers() const { return live_; }
    u32 lost() const { return lost_; } // buffers whose memory is kept for good, because the GPU did not reset

    Result submit(const MalumQueuedCl &job, u64 owner, u64 &number);
    Result submit(const MalumQueuedClLong &job, u64 owner, u64 &number);
    // cfg[0]: the first job of a compute chain. picture: the handle of a desktop picture that it brings onto the panel.
    Result submit(const MalumQueuedCsd &job, u64 owner, u64 &number, u32 picture = 0);
    // The display has a picture from its swap until it has copied it: hand_over() at the swap, let_go() with the number that
    // returned, before WindowServer may draw into the surface again.
    u64 hand_over(const void *surface);
    void let_go(u64 number);
    // Is a picture whole when it goes onto the panel? early: drawing jobs sent before its panel job that had not ended when that
    // did. late: jobs that wrote into a picture while the display had it. Both must stay 0. again: jobs that wrote into the newest
    // picture after the display had let go of it. That is WindowServer's right: a free surface may be the next one, too.
    struct Order {
        u64 pictures, early, late, again;
    };
    Order order() const;
    // The newest job that may have written into this surface since the CPU's caches last forgot it; 0: none. A CPU that wants to look at
    // it waits for that job, which may have ended long ago, and then calls to_cpu: the job may have said that its maintenance is
    // somebody else's, and nobody else knows of all who read the surface.
    //
    // Both know only the jobs of owners who have said, before their first one, that they rely on it. For all others nothing changes: an older
    // plug-in tells of a picture when the GPU is done, and takes locks of its own that are not meant to wait.
    Result relies_on_lock(u64 owner);
    u64 writer(const void *surface) const;
    // The newest job that names it at all. A CPU that wants to write waits for that one: what the job reads must not change.
    u64 user(const void *surface) const;
    void to_cpu(const void *surface);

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
        // Whose job it was, and its buffer at the address or the last one before it, as its memory was when the job
        // was taken back: 0 bytes: none.
        u64 owner, near_va, near_bytes;
        bool near_named; // by the job
        bool desktop;    // one of its clients
        // the address was in a buffer that went away: how many jobs had been submitted since. 0 bytes: it was not.
        u64 gone_va, gone_bytes, gone_jobs;
        u64 near_kind; // what the program calls the one before the address
        u32 access;    // what the GPU wanted there: 1 instructions, 2 to read, 3 to write; 0: something else
    };
    // The buffers of an owner that went away last, the newest first; false: no more.
    struct Gone {
        u64 owner, va, bytes, job; // job: submitted by then
    };
    bool gone(u64 owner, u32 n, Gone &out) const;
    bool failure(u64 number, Failure &out) const;

    // From a thread after an interrupt, and before status() is asked: hands the memory of ended jobs back to the
    // CPU, frees what was released meanwhile, and counts the jobs as completed, in order.
    void collect();
    bool work_to_collect() const;
    bool busy() const { return completed_ < submitted_; }
    // The GPU takes no more jobs until the next start: it was halted, or did not come back from a reset.
    bool given_up() {
        const GpuLock l(platform_);
        return gpu_.dead();
    }
    // Under the spin lock: has a whole job ended since the last call? If not, a look at the queue finds nothing new.
    bool ended() {
        const bool any = ended_;
        ended_ = false;
        return any;
    }
    u64 failed() const { return failed_; }                 // jobs since the start
    // Since the start: jobs taken, and the bytes over which the CPU's caches were cleaned for them. spared: not cleaned before a
    // job, because the program said that nothing is left in the caches.
    struct Cleaned {
        u64 jobs, before, after, spared;
    };
    const Cleaned &cleaned() const { return cleaned_; }
    // A test: the desktop's next jobs point to an address without memory and fail. Not those of `except`, the display driver.
    void spoil_desktop(u32 jobs, u64 except) { spoil_ = jobs, spared_ = except; }
    u32 spoil_left() const { return spoil_; }
    u64 desktop_failed() const { return desktop_failed_; } // the desktop's, by their own fault
    u32 spaces() const { return live_spaces_; }
    u32 moves() const { return moves_; } // how often an address space was taken from one owner for another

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
    static constexpr u32 Hardware = 16, None = ~0u;
    struct Tables final : TableMemory { // for the others: they must not use up what the desktop needs
        TableMemory &memory;
        u32 used = 0;
        explicit Tables(TableMemory &m) : memory(m) {}
        u64 alloc() override {
            const u64 pa = used < OtherTables ? memory.alloc() : 0;
            used += pa != 0;
            return pa;
        }
        void free(u64 pa) override {
            used--;
            memory.free(pa);
        }
        u64 *at(u64 pa) override { return memory.at(pa); }
        void clean(u64 *entry, size_t count) override { memory.clean(entry, count); }
    };
    struct Space {
        PageTable table;
        u64 owner, used;                 // used: when it last had a job, by job number
        u32 as, buffers, jobs, failures; // as: None while it is not in the hardware
        bool live, leaving, desktop;     // leaving: its owner has gone, but jobs still run
        bool lock;                       // relies_on_lock
    };
    bool flush(const Space &s, u64 va, u64 bytes,
               bool new_only = false); // false: the GPU may still reach the memory
    Space *space(u64 owner, bool create);
    bool enter(Space &s); // into the hardware; false: all are busy
    bool leave(Space &s); // out of it; false: the GPU may still use its table
    void drop(Space &s);  // if nothing needs it any more
    bool is_desktop(u64 owner) const;
    bool spoiled(u64 owner);
    struct Buffer {
        Pages pages;
        u64 owner;
        u32 va;
        u32 uses, space;
        u64 written; // a surface: the last job that may write into it, until the CPU's caches have forgotten it (to_cpu)
        u64 used;    // a surface: the last job that names it
        bool live, dying, adopted, mapped;
        u64 kind;
    };
    struct Work;
    void will_use(const Work &w, u32 picture);
    u64 newest(const void *surface, u64 Buffer::*which) const;
    struct Work {
        u64 number;
        u32 count, handles[MALUM_JOB_BUFFERS_LONG], left; // left: hardware jobs that have not ended
        u32 space, as;
        u32 status;
        bool sync;
        u32 marks;         // which bits of the handles are marks
        bool draws, shows; // a drawing job; a picture's panel job
    };
    void drawn_late(const Work &w);
    Result insert(const Pages &pages, Space &s, bool adopted, u32 &handle, u32 &va, u64 kind);
    void remove(u32 index);
    Buffer *find(u32 handle, u64 owner);
    u32 place(u32 space, u64 bytes) const;
    static u32 marks(u32 flags) { // the bits of a handle that are not its number
        return (flags & MALUM_JOB_MARKS_READS ? MALUM_JOB_READS : 0) |
               (flags & MALUM_JOB_MARKS_CLEAN ? MALUM_JOB_CLEAN : 0);
    }
    Result begin(const u32 *handles, u32 count, u32 flags, u64 owner, Work *&w);
    Result render(const MalumClJob &cl, const u32 *handles, u32 count, u32 flags, u64 owner, u64 &number);
    void explain(const Work &w); // why it failed, for the log
    void finish(Work &w);

    Gpu &gpu_;
    Platform &platform_;
    Tables tables_{platform_};
    Cleaned cleaned_ = {};
    Space spaces_[Spaces] = {};
    Space *in_[Hardware] = {};    // by hardware address space
    u64 desktops_[Desktops] = {}; // WindowServer opens several, the display driver has one
    u32 live_spaces_ = 0, moves_ = 0, foreign_buffers_ = 0, foreign_jobs_ = 0; // foreign: not the desktop's
    Buffer buffers_[Buffers] = {};
    u16 order_[Buffers] = {}; // live buffers by space, then by address
    u32 live_ = 0, lost_ = 0, spoil_ = 0;
    u64 spared_ = 0;
    Work work_[Depth] = {}; // work number n is in entry n % Depth
    u32 last_[Slots] =
        {}; // what submit() of the GPU returned: the slots do not wait for one another by themselves
    struct Shown {
        const void *surface;
        u64 from, to; // the last jobs sent before the display got it and before it let go of it
    } shown_[8] = {}; // the newest is handed_ % 8
    u64 handed_ = 0, pictures_ = 0, late_ = 0, again_ = 0;
    u64 submitted_ = 0, completed_ = 0, failed_last_ = 0, failed_ = 0, desktop_failed_ = 0;
    struct {
        u64 address;
        bool seen;
        u32 status;
    } faults_[Hardware] = {}; // from here on: under the spin lock, as is Work's left and status
    u64 early_ = 0;
    bool ended_ = false;
    Failure failures_[8] = {}; // why; that a job has failed is known for the last Remembered ones
    static constexpr u32 Remembered = 1024;
    uint8_t ended_badly_[Remembered / 8] = {}; // a bit for each job, by its number
    Gone gone_[256] = {};
    u32 gone_next_ = 0;
    u32 failure_next_ = 0;
};
} // namespace g77

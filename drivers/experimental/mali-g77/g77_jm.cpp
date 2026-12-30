/* SPDX-License-Identifier: MIT
 * Hardware facts of the job slots from: Panfrost for FreeBSD, panfrost_regs.h (BSD-2-Clause); Mesa (MIT); Linux's panfrost
 * (GPL-2.0), as plain facts in a written specification; measured on the device. The slots' code was written from that
 * specification alone, without the driver it replaces or another one at hand. No code taken.
 * Hardware facts of the reset, the power and the MMU from: Linux's panfrost (GPL-2.0) and panthor (GPL-2.0 or MIT). */
#include "g77_jm.hpp"

namespace g77 {
namespace {
enum : u32 {
    GpuId = 0x000,
    MmuFeatures = 0x014,
    AsPresent = 0x018,
    JsPresent = 0x01c,
    GpuRaw = 0x020,
    GpuClear = 0x024,
    GpuMask = 0x028,
    GpuCommand = 0x030,
    ShaderPresent = 0x100,
    TilerPresent = 0x110,
    L2Present = 0x120,
    ShaderReady = 0x140,
    TilerReady = 0x150,
    L2Ready = 0x160,
    ShaderOn = 0x180,
    TilerOn = 0x190,
    L2On = 0x1a0,
    ShaderOff = 0x1c0,
    TilerOff = 0x1d0,
    CoherencyEnable = 0x304,
    JmConfig = 0xf00,
    ShaderConfig = 0xf04,
    JobRaw = 0x1000,
    JobClear = 0x1004,
    JobMask = 0x1008,
    JobState = 0x1010,
    MmuRaw = 0x2000,
    MmuClear = 0x2004,
    MmuMask = 0x2008,
};
enum : u32 {
    SoftReset = 1,
    HardReset = 2,
    CleanInvalidate = 8,
    ResetDone = 1u << 8,
    CachesDone = 1u << 17,
    GpuFaults = 1u << 0 | 1u << 7
};
enum : u32 { AsUpdate = 1, AsLock = 2, AsFlushTables = 4, AsFlushMemory = 5 };
constexpr u32 MmuTimeout = 10000; // us, with interrupts off

// Job slots. Addresses, commands and configuration: Panfrost for FreeBSD, panfrost_regs.h (BSD-2-Clause) [BSD]
constexpr u32 slot_reg(unsigned slot, u32 reg) {
    return 0x1800 + slot * 0x80 + reg;
}
enum : u32 {
    SlotHead = 0x00,
    SlotConfig = 0x18,
    SlotCommand = 0x20,
    SlotStatus = 0x24,
    NextHead = 0x40,
    NextCores = 0x50,
    NextConfig = 0x58,
    NextCommand = 0x60, // not 0 as long as a job waits there
    NextFlushId = 0x70
};
enum : u32 {
    SlotNone = 0,
    SlotStart = 1,
    SlotHardStop0 = 5,
    SlotHardStop1 = 7
}; // stops only a chain with mark 0 or 1 [GPL]
enum : u32 {
    CleanInvalidateBefore = 3 << 8,
    MarkBit = 11,
    CleanInvalidateAfter = 3 << 12,
    SkipFlushSinceId = 1 << 14, // [BSD]; meaning: Mesa, panthor_drm.h [MESA]
    ThreadPriority = 8 << 16    // [BSD]; the device reads back 0 [DEV]
};
// A slot whose job ended well shows 0 [DEV]; the job's header, and perhaps other revisions, 1 [MESA]
constexpr bool ended_well(u32 status) {
    return status <= 1;
}
constexpr Slot BothSlots[] = {Fragment, Vertex};
constexpr u32 good_bit(unsigned slot) {
    return 1u << slot;
}
constexpr u32 bad_bit(unsigned slot) {
    return 0x10000u << slot;
}

// Rare and never in a hurry: small instead of fast, as the kext has little room.
#define G77_RARE __attribute__((cold, minsize, noinline))

constexpr u32 as_reg(unsigned as, u32 reg) {
    return 0x2400 + as * 0x40 + reg;
}
enum : u32 {
    AsTable = 0x00,
    AsAttributes = 0x08,
    AsLockAddress = 0x10,
    AsCommand = 0x18,
    AsFaultStatus = 0x1c,
    AsFaultAddress = 0x20,
    AsStatus = 0x28,
    AsConfig = 0x30
};

// An address space's two bits in the MMU's interrupt registers, and a slot's two in the job interrupt's
constexpr u32 both(unsigned slot) {
    return 0x10001u << slot;
}

// attribute 0: uncached, 1: write-back in the GPU's L2
constexpr u64 Attributes = 0x4c | 0x8f << 8;
// 4 KiB AArch64 tables, 48-bit input, tables read through the L2
constexpr u64 TableConfig = 6 | 7 << 6 | 2 << 24 | 1 << 30;

constexpr u64 Valid = 1, Table = 2, Page = 2, AddressMask = 0x0000fffffffff000ull;
constexpr unsigned shift(unsigned level) {
    return 39 - 9 * level;
}
} // namespace

// ---- page tables ---------------------------------------------------------------------------------------
bool PageTable::init(TableMemory &memory) {
    memory_ = &memory;
    root_ = memory.alloc();
    return root_ != 0;
}
G77_RARE void PageTable::drop(u64 table, unsigned level) {
    if (level < 3)
        for (unsigned i = 0; i < 512; i++) {
            const u64 e = memory_->at(table)[i];
            if ((e & 3) == (Valid | Table)) drop(e & AddressMask, level + 1);
        }
    memory_->free(table);
}
G77_RARE void PageTable::destroy() {
    if (root_) drop(root_, 0);
    root_ = 0;
}
u64 *PageTable::entry(u64 va, unsigned level, bool create) {
    u64 table = root_;
    for (unsigned l = 0;; l++) {
        u64 *e = memory_->at(table) + (va >> shift(l) & 511);
        if (l == level) return e;
        if (!(*e & Valid)) {
            if (!create) return nullptr;
            const u64 next = memory_->alloc();
            if (!next) return nullptr;
            *e = next | Valid | Table;
            memory_->clean(e, 1);
        } else if (!(*e & Table)) {
            return nullptr; // a block is in the way
        }
        table = *e & AddressMask;
    }
}
bool PageTable::map(u64 va, u64 pa, u64 size, u32 flags) {
    if (!size || (va | pa | size) & 0xfff || va + size > 1ull << 48 || va + size < va) return false;
    // not global, accessed, inner shareable, unprivileged; read-only unless asked
    u64 bits = Valid | (flags & MapUncached ? 0 : 1 << 2) | 1 << 6 | 3 << 8 | 1 << 10 | 1 << 11;
    if (!(flags & MapWrite)) bits |= 1 << 7;
    if (!(flags & MapExecute)) bits |= 3ull << 53;
    for (u64 done = 0; done < size;) {
        const u64 v = va + done, p = pa + done;
        u64 *e = nullptr;
        if (!((v | p) & 0x1fffff) && size - done >= 0x200000) {
            // A table that is left from smaller pages stays: the GPU may still hold it, so it cannot be freed here.
            e = entry(v, 2, true);
            if (e && !*e) {
                *e = p | bits;
                memory_->clean(e, 1);
                done += 0x200000;
                continue;
            }
        }
        e = entry(v, 3, true);
        if (!e || *e & Valid) {
            unmap(va, done);
            return false;
        }
        // the rest of this table in one go, one clean for all of it
        size_t n = 0;
        const size_t room = 512 - (v >> 12 & 511);
        while (n < room && done < size && !(e[n] & Valid)) {
            e[n++] = (pa + done) | bits | Page;
            done += 0x1000;
        }
        memory_->clean(e, n);
        if (done < size && n < room) {
            unmap(va, done);
            return false;
        }
    }
    return true;
}
void PageTable::unmap(u64 va, u64 size) {
    for (u64 done = 0; done < size;) {
        const u64 v = va + done;
        u64 *e2 = entry(v, 2, false);
        if (e2 && (*e2 & 3) == Valid) {
            *e2 = 0;
            memory_->clean(e2, 1);
            done += 0x200000;
            continue;
        }
        const size_t n0 = 512 - (v >> 12 & 511), left = (size - done) >> 12, n = n0 < left ? n0 : left;
        if (u64 *e = e2 ? entry(v, 3, false) : nullptr) {
            for (size_t i = 0; i < n; i++)
                e[i] = 0;
            memory_->clean(e, n);
        }
        done += (u64)n << 12;
    }
}

// ---- power ---------------------------------------------------------------------------------------------
bool Gpu::poll(u32 reg, u32 mask, u32 value, u32 timeout_us) {
    for (u32 t = 0;; t += 2) {
        if ((io_.read(reg) & mask) == value) return true;
        if (t >= timeout_us) return false;
        io_.delay_us(2);
    }
}
G77_RARE bool Gpu::reset() {
    io_.write(GpuMask, 0);
    io_.write(JobMask, 0);
    io_.write(MmuMask, 0);
    io_.write(GpuClear, ResetDone);
    io_.write(GpuCommand, SoftReset);
    stuck_ = !poll(GpuRaw, ResetDone, ResetDone, 10000);
    if (stuck_) {
        io_.write(GpuCommand, HardReset);
        stuck_ = !poll(GpuRaw, ResetDone, ResetDone, 10000);
    }
    return !stuck_;
}
G77_RARE Gpu::Error Gpu::reset_and_power() {
    if (!reset()) return Error::Reset;
    io_.write(GpuClear, ~0u);
    io_.write(CoherencyEnable, 31);    // no snooping on this SoC
    io_.write(ShaderConfig, 1u << 29); // TTRX_2968, TTRX_3162
    io_.write(JmConfig, 0xf << 16);    // vertices per IDVS group
    io_.write(L2On, info_.l2);
    if (!poll(L2Ready, info_.l2, info_.l2, 20000)) return Error::L2;
    io_.write(ShaderOn, info_.shader);
    if (!poll(ShaderReady, info_.shader, info_.shader, 20000)) return Error::Shader;
    io_.write(TilerOn, info_.tiler);
    if (!poll(TilerReady, info_.tiler, info_.tiler, 20000)) return Error::Tiler;
    lies_ = false;
    for (unsigned as = 0; as < 16; as++)
        if (info_.as_present >> as & 1 && !program(as)) return Error::Mmu;
    hung_ = flush_.update_due = false;
    fault_mask_ = ~0u;
    off_ = 0;
    io_.write(JobClear, ~0u);
    io_.write(MmuClear, ~0u);
    io_.write(GpuMask, GpuFaults);
    io_.write(JobMask, both(Fragment) | both(Vertex));
    io_.write(MmuMask, ~0u);
    return Error::None;
}
G77_RARE Gpu::Error Gpu::start() {
    if (halted_) return Error::Halted;
    info_ = {io_.read(GpuId), io_.read(MmuFeatures), io_.read(AsPresent), io_.read(JsPresent), 0, 0, 0};
    if (info_.id >> 16 != 0x9080) return Error::WrongGpu;
    info_.l2 = io_.read(L2Present);
    info_.shader = io_.read(ShaderPresent);
    info_.tiler = io_.read(TilerPresent);
    if (Error e = reset_and_power(); e != Error::None) return e;
    // Seen on this chip under Linux: the first job after the first power-up is taken and never runs, and
    // runs after a second reset.
    if (Error e = reset_and_power(); e != Error::None) return e;
    dead_ = false;
    return Error::None;
}
G77_RARE void Gpu::stop() {
    io_.write(JobMask, 0);
    io_.write(MmuMask, 0);
    io_.write(GpuMask, 0);
    io_.write(TilerOff, info_.tiler);
    io_.write(ShaderOff, info_.shader);
}
G77_RARE bool Gpu::cores_on() {
    io_.write(ShaderOn, info_.shader);
    io_.write(TilerOn, info_.tiler);
    return poll(ShaderReady, info_.shader, info_.shader, 5000) &&
           poll(TilerReady, info_.tiler, info_.tiler, 5000);
}
G77_RARE bool Gpu::lie_down() {
    if (dead_ || held_ || lies_ || hung_ || off_ || flush_.active || !no_jobs() || !idle()) return false;
    io_.write(GpuClear, CachesDone);
    io_.write(GpuCommand, CleanInvalidate);
    if (!poll(GpuRaw, CachesDone, CachesDone, 2000)) return false;
    io_.write(GpuClear, CachesDone);
    io_.write(TilerOff, info_.tiler);
    io_.write(ShaderOff, info_.shader);
    lies_ = true;
    if (poll(ShaderReady, info_.shader, 0, 5000) && poll(TilerReady, info_.tiler, 0, 5000)) return true;
    get_up();
    return false;
}
G77_RARE void Gpu::get_up() {
    if (!lies_ || dead_) return;
    if (!cores_on()) {
        hung_ = true; // and still lying, so that no job starts before the reset
        return;
    }
    lies_ = false;
    start_ready();
}
G77_RARE bool Gpu::halt() {
    halted_ = true;
    if (!dead_) {
        dead_ = true;
        (void)reset();
        end_everything();
    }
    return !stuck_;
}

// ---- address spaces ------------------------------------------------------------------------------------
bool Gpu::command(unsigned as, u32 op) {
    if (!poll(as_reg(as, AsStatus), 1, 0, MmuTimeout)) return false;
    io_.write(as_reg(as, AsCommand), op);
    return poll(as_reg(as, AsStatus), 1, 0, MmuTimeout);
}
void Gpu::region(unsigned as, u64 region) {
    io_.write(as_reg(as, AsLockAddress), (u32)region);
    io_.write(as_reg(as, AsLockAddress) + 4, (u32)(region >> 32));
}
bool Gpu::program(unsigned as) {
    configure(as, roots_[as]);
    return command(as, AsUpdate);
}
void Gpu::configure(unsigned as, u64 table) {
    const u64 config = table ? TableConfig : 1; // 1: nothing is mapped
    const u64 attributes = table ? Attributes : 0;
    io_.write(as_reg(as, AsTable), (u32)table);
    io_.write(as_reg(as, AsTable) + 4, (u32)(table >> 32));
    io_.write(as_reg(as, AsAttributes), (u32)attributes);
    io_.write(as_reg(as, AsAttributes) + 4, (u32)(attributes >> 32));
    io_.write(as_reg(as, AsConfig), (u32)config);
    io_.write(as_reg(as, AsConfig) + 4, (u32)(config >> 32));
}
void Gpu::flush_start(unsigned as, u64 va, u64 size, bool new_only) {
    unsigned width = 15; // the smallest region is 32 KiB
    while (width < 48 && (va ^ (va + size - 1)) >> width)
        width++;
    flush_ = {.region = (va & ~((1ull << width) - 1)) | (width - 1),
              .command = new_only ? AsFlushTables : AsFlushMemory,
              .resets = resets_,
              .as = as,
              .step = 0,
              .active = size != 0,
              .update_due = false};
}
Gpu::Flush Gpu::flush_run(u32 wait_us) {
    const u32 status = as_reg(flush_.as, AsStatus), command = as_reg(flush_.as, AsCommand);
    while (flush_.active) {
        if (dead_ || resets_ != flush_.resets) break; // a reset has ended everything, or nothing will
        if (!poll(status, 1, 0, wait_us)) return Flush::Waits;
        // First answer a fault: a command that waits for the job would never end.
        if (io_.read(MmuRaw) & fault_mask_ & both(flush_.as)) switch_off(flush_.as);
        if (flush_
                .update_due) { // a fault was reported meanwhile; the update ends the lock, so from the start again
            flush_.update_due = false;
            flush_.step = 0;
            configure(flush_.as, off_ >> flush_.as & 1 ? 0 : roots_[flush_.as]);
            io_.write(command, AsUpdate);
        } else if (flush_.step == 0) {
            flush_.step = 1;
            region(flush_.as, flush_.region);
            io_.write(command, AsLock);
        } else if (flush_.step == 1) {
            flush_.step = 2;
            io_.write(command, flush_.command); // it ends the lock
        } else {
            break;
        }
    }
    flush_.active = false;
    if ((off_ || order_ & FlushAll) && !dead_) start_ready(); // jobs may wait for it
    return dead_ && stuck_ ? Flush::Stuck : Flush::Done;
}
G77_RARE void Gpu::flush_late(bool again) {
    if (!flush_.active || dead_ || resets_ != flush_.resets) return;
    if (again) return recover();
    // A job that waits for a translation holds the command up. It must not be there any more when the GPU is reset.
    if (io_.read(MmuRaw) & fault_mask_ & both(flush_.as)) switch_off(flush_.as);
    stop_space(flush_.as);
}
bool Gpu::flush(unsigned as, u64 va, u64 size, bool new_only) {
    flush_start(as, va, size, new_only);
    Flush f;
    for (unsigned late = 0; (f = flush_run(FlushPatience)) == Flush::Waits; late++)
        flush_late(late != 0);
    return f == Flush::Done;
}
G77_RARE bool Gpu::bind(unsigned as, const PageTable &table) {
    if (!(info_.as_present >> as & 1) || !table.root()) return false;
    roots_[as] = table.root();
    return flush(as, 0, 1ull << 48) && program(as);
}
G77_RARE bool Gpu::unbind(unsigned as) {
    roots_[as] = 0;
    return flush(as, 0, 1ull << 48) && program(as);
}

bool Gpu::assign(unsigned as, u64 root) {
    if (!(info_.as_present >> as & 1) || off_ >> as & 1) return false;
    const u64 before = roots_[as];
    roots_[as] = root;
    if (dead_ || program(as)) return true;
    roots_[as] = before;
    hung_ = true;
    return false;
}

// ---- jobs ----------------------------------------------------------------------------------------------
/* The two job slots: what waits, what is in the hardware, who has ended, what hangs. Written from a specification of the
 * hardware and of the behavior, without another driver's code. Facts about the hardware carry their source: [BSD], [MESA]
 * as above, [DEV] seen on the device, [GPL] known only from Linux's panfrost and stated in our own words.
 *
 * A slot has two places, the current chain and the next. After a good end it takes the next one by itself [DEV]; after a bad
 * one it stands still until the failure bit is cleared ([DEV], the last part [GPL]). Line::placed counts the jobs in both. */
u32 Gpu::submit(Slot slot, const Job &job) {
    Line &l = lines_[slot];
    if (dead_ || !job.chain || job.as > 15 || l.count == Queue) return 0;
    if (!++l.last) l.last = 1; // 0 means none
    const u32 number = l.last;
    l.ring[(l.first + l.count++) % Queue] = {job, number};
    start_ready(); // it may even end in there
    return number;
}
unsigned Gpu::queued(Slot slot) const {
    return lines_[slot].count;
}
bool Gpu::active(Slot slot) const {
    return lines_[slot].placed != 0;
}
void Gpu::hold(bool on) {
    held_ = on;
    if (!on) start_ready();
}
bool Gpu::idle() {
    if (!none_in_hardware()) return false;
    for (unsigned s = 0; s < Slots; s++)
        if (io_.read(slot_reg(s, NextCommand)) || (io_.read(slot_reg(s, SlotStatus)) & 0xff) == Active)
            return false;
    return true;
}
bool Gpu::holds_space(unsigned as) const {
    for (const Line &l : lines_)
        for (unsigned i = 0; i < l.placed; i++)
            if (l.at(i).job.as == as) return true;
    return false;
}
bool Gpu::no_jobs() const {
    return !lines_[Fragment].count && !lines_[Vertex].count;
}
bool Gpu::none_in_hardware() const {
    return !lines_[Fragment].placed && !lines_[Vertex].placed;
}

// Reports the slot's first job and forgets it.
void Gpu::finish(Slot slot, u32 status) {
    Line &l = lines_[slot];
    const Entry &e = l.at(0);
    const u32 number = e.number;
    void *const cookie = e.job.cookie;
    l.first = (l.first + 1) % Queue;
    l.count--;
    if (l.placed) l.placed--;
    l.good = l.good << 1 | (status == Done);
    events_.job_finished(slot, number, cookie, status);
}

// What has become of the job that this one waits for
Gpu::Before Gpu::before(const Job &job) const {
    if (!job.after) return Before::Good;
    const Line &l = lines_[job.after_slot];
    // how many numbers were given after that one; 0 is never given
    const u32 newer = l.last - job.after - (job.after > l.last);
    if (newer < l.count) return Before::Waits;
    const u32 age = newer - l.count;
    return job.only_order || age >= 64 || l.good >> age & 1 ? Before::Good : Before::Bad;
}

// For tests (FlushAll, Alone). The lock is held for as long as the MMU takes.
G77_RARE bool Gpu::may_start_alone(unsigned as) {
    if (!none_in_hardware()) return false;
    if (!(order_ & FlushAll) || flushes_.given_up >= MostGivenUp) return true;
    if (flush_.active || hung_) return false; // not between the commands of another flush
    const u64 start = io_.now_us();
    if (!poll(as_reg(as, AsStatus), 1, 0, MmuTimeout) || !(region(as, 47), command(as, AsLock)) ||
        !command(as, AsFlushMemory)) {
        flushes_.given_up++;
        hung_ = true;
        return false;
    }
    flushes_.done++;
    if (const u64 us = io_.now_us() - start; us > flushes_.longest_us) flushes_.longest_us = us;
    return true;
}

// Hands the slot's first job that is not in the hardware to the next place, which is empty.
void Gpu::place(Slot slot) {
    Line &l = lines_[slot];
    const Job &job = l.at(l.placed).job;
    // The GPU does not snoop: without the flushes it reads old data, and the CPU and the display do [DEV]
    u32 config = job.as | l.mark(l.placed) << MarkBit | ThreadPriority;
    if (!job.keep_caches_before) config |= CleanInvalidateBefore;
    if (!job.keep_caches_after) config |= CleanInvalidateAfter;
    if (job.flush_id) config |= SkipFlushSinceId;
    io_.write(slot_reg(slot, NextHead), (u32)job.chain);
    io_.write(slot_reg(slot, NextHead) + 4, (u32)(job.chain >> 32));
    io_.write(slot_reg(slot, NextCores), info_.shader);
    io_.write(slot_reg(slot, NextCores) + 4, 0);
    io_.write(slot_reg(slot, NextConfig), config);
    io_.write(slot_reg(slot, NextFlushId), job.flush_id);
    l.fly(l.placed) = {};
    l.placed++;
    io_.write(slot_reg(slot, NextCommand), SlotStart); // last: from here on the place is the hardware's
}
// One step for the slot's first job that is not in the hardware. False: it has to wait, or there is none.
bool Gpu::advance(Slot slot) {
    Line &l = lines_[slot];
    const unsigned places = slot == Vertex && order_ & OneVertexJob ? 1 : 2;
    if (l.placed == l.count || l.placed >= places) return false;
    const Job &job = l.at(l.placed).job;
    const Before b = before(job);
    if (b == Before::Waits) return false;
    if (b == Before::Bad) {
        if (l.placed) return false; // reports stay in order
        finish(slot, Terminated);
        return true;
    }
    // hung_: a reset is near, and would end it
    if (held_ || lies_ || hung_ || off_ >> job.as & 1) return false;
    if (io_.read(slot_reg(slot, NextCommand))) return false;
    if (order_ & (FlushAll | Alone) && !may_start_alone(job.as)) return false;
    place(slot);
    return true;
}
void Gpu::start_ready() {
    if (dead_) return;
    if (off_) switch_on();
    // A job that is given up can release one in the other slot. Each step places or reports a job, so this ends.
    while (advance(Fragment) || advance(Vertex)) {
    }
}

Gpu::Sample Gpu::sample(Slot slot) {
    return {io_.read(slot_reg(slot, SlotStatus)) & 0xff, io_.read(slot_reg(slot, SlotHead)),
            io_.read(slot_reg(slot, SlotConfig)), io_.read(slot_reg(slot, NextCommand))};
}
G77_RARE void Gpu::look_at_slots(Look &l) {
    for (unsigned s = 0; s < Slots; s++) {
        const Sample x = sample((Slot)s);
        l.slot[s] = {x.status, x.head, x.config, x.next};
    }
}

void Gpu::note_empty(Slot slot) {
    Ends &ends = ends_[slot];
    ends.empty++;
    if (!ends.both_at) return;
    const u64 us = io_.now_us() - ends.both_at;
    if (us > ends.longest_us) ends.longest_us = us;
    ends.both_at = 0;
}
// JobState shows an empty slot where two jobs were. Has the second one ended well, too? The slot's last look decides.
bool Gpu::second_ended(Slot slot) {
    const Line &l = lines_[slot];
    Ends &ends = ends_[slot];
    ends.both++;
    ends.both_at = io_.now_us();
    Sample at[3];
    bool agrees = false, early = false;
    for (u32 i = 0; i < 3; i++) {
        if (i) io_.delay_us(i); // after 0, 1 and 3 us
        const Sample x = at[i] = sample(slot);
        agrees = ended_well(x.status) && !x.next && (x.config >> MarkBit & 1) == l.mark(1);
        early |= !agrees;
    }
    // It may have failed after the raw bits were read. The status shows that before the failure bit does [DEV].
    // It stays in the books then, and its own interrupt ends it.
    const u32 raw = io_.read(JobRaw);
    if ((!ended_well(at[2].status) && at[2].status != Active) || raw & bad_bit(slot)) return false;
    if (early) {
        ends.early++;
        early_ = {.slot = slot,
                  .number = l.at(1).number,
                  .first_chain = (u32)l.at(0).job.chain,
                  .chain = (u32)l.at(1).job.chain,
                  .clock_khz = clock_khz_,
                  .looks = 3,
                  .clock_us = io_.now_us() - clock_at_,
                  .at = {at[0], at[1], at[2]}};
    }
    if (!agrees) {
        ends.kept++;
        lines_[slot].fly(1).kept = true;
        return false;
    }
    // It ended only after the clear? Its bit goes with it, or the slot's next job would be taken for done.
    if (raw & good_bit(slot)) {
        io_.write(JobClear, good_bit(slot));
        note_empty(slot);
    }
    return true;
}
// Only good ends, one or two: there is one bit for both [DEV].
void Gpu::take_success(Slot slot, u32 bits) {
    Line &l = lines_[slot];
    io_.write(JobClear, bits); // JobState is taken now, for this slot [GPL]
    const u32 state = io_.read(JobState);
    const unsigned left = (state >> slot & 1) + (state >> (16 + slot) & 1); // running, waiting [GPL]
    unsigned ended = l.placed > left ? l.placed - left : 0;
    if (ended == 2 && !second_ended(slot)) ended = 1;
    if (!ended) note_empty(slot);
    while (ended--)
        finish(slot, Done);
}
// The current job ended badly, and the slot stands still until the bit is cleared.
G77_RARE void Gpu::take_failure(Slot slot, u32 bits) {
    Line &l = lines_[slot];
    const u32 status = io_.read(slot_reg(slot, SlotStatus)) & 0xff;
    // One that waits has not run. It would start at the clear [GPL], so it is taken back; start_ready() decides anew.
    const bool waits = io_.read(slot_reg(slot, NextCommand)) != 0;
    if (waits) io_.write(slot_reg(slot, NextCommand), SlotNone);
    io_.write(JobClear, bits);
    if (waits && l.placed) l.placed--;
    if (!l.placed) note_empty(slot);
    while (l.placed > 1)
        finish(slot, Done); // the slot went on after it, so it ended well
    if (l.placed) finish(slot, is_fault(status) ? status : (u32)Terminated);
}
// Reports what has ended and starts nothing. Clears only bits that it has read: what comes later raises the line again.
void Gpu::take_ends() {
    const u32 raw = io_.read(JobRaw) & (both(Fragment) | both(Vertex));
    if (!raw) return;
    // A fault of the job that failed must not be taken for one of the next job in its address space.
    if (raw >> 16 && io_.read(MmuRaw) & fault_mask_) mmu_interrupt();
    for (Slot slot : BothSlots) {
        const u32 bits = raw & both(slot);
        if (bits & bad_bit(slot))
            take_failure(slot, bits);
        else if (bits)
            take_success(slot, bits);
    }
}
void Gpu::job_interrupt() {
    take_ends();
    start_ready();
}

// What the registers say about an address space and the slots; for the log of a fault. Changes nothing.
G77_RARE Gpu::Look Gpu::look(unsigned as) {
    Look l;
    l.mmu_raw = io_.read(MmuRaw);
    l.mmu_masked = io_.read(MmuRaw + 0xc);
    l.mmu_mask = io_.read(MmuMask);
    l.job_raw = io_.read(JobRaw);
    l.job_state = io_.read(JobState);
    l.gpu_raw = io_.read(GpuRaw);
    l.as_status = io_.read(as_reg(as, AsStatus));
    l.fault_status = io_.read(as_reg(as, AsFaultStatus));
    l.fault_address = io_.read(as_reg(as, AsFaultAddress)) | (u64)io_.read(as_reg(as, AsFaultAddress) + 4)
                                                                 << 32;
    l.config = io_.read(as_reg(as, AsConfig));
    look_at_slots(l);
    return l;
}

/* A page fault. The access waits for the MMU, and the job with it. On the device (2026-12-27) a hard stop and an update
 * with the same tables did not end such a job. So the address space is switched off, which refuses every access that
 * waits, and its jobs are stopped. It is switched on again when none of them is in the hardware any more; until then
 * its faults are of no interest. */
G77_RARE void Gpu::switch_off(unsigned as) {
    fault_looks_[0] = look(as);
    report(as);
    stop_space(as);
    off_ |= 1u << as;
    fault_mask_ &= ~both(as);
    io_.write(MmuMask, fault_mask_);
    io_.write(MmuClear, both(as));
    // The registers are written only while no command runs: it is not known when the MMU looks at them.
    // Nobody waits for the command here: the next one does.
    if (flush_.active && flush_.as == as)
        flush_.update_due =
            true; // not between its commands: whoever waits for the flush sends it, or resets the GPU
    else if (poll(as_reg(as, AsStatus), 1, 0, 50)) {
        configure(as, 0);
        io_.write(as_reg(as, AsCommand), AsUpdate);
    } else
        hung_ = true;
    fault_looks_[1] = look(as);
}
G77_RARE void Gpu::switch_on() {
    for (unsigned as = 0; as < 16; as++) {
        if (!(off_ >> as & 1) || hung_) continue;
        if ((flush_.active && flush_.as == as) || holds_space(as)) continue;
        // What a stopped job left in the L2 goes to memory now, not later on top of what the CPU draws there.
        if (!poll(as_reg(as, AsStatus), 1, 0, MmuTimeout) || !(region(as, 47), command(as, AsLock)) ||
            !command(as, AsFlushMemory) || !program(as)) {
            hung_ = true;
            continue;
        }
        io_.write(MmuClear, both(as));
        off_ &= ~(1u << as);
        fault_mask_ |= both(as);
        io_.write(MmuMask, fault_mask_);
    }
}
G77_RARE void Gpu::report(unsigned as) {
    const u32 status = io_.read(as_reg(as, AsFaultStatus));
    const u64 address = io_.read(as_reg(as, AsFaultAddress)) | (u64)io_.read(as_reg(as, AsFaultAddress) + 4)
                                                                   << 32;
    events_.mmu_fault(as, status, address);
}
// Takes the second job of a slot out of the next place, unless it has moved up. Then it stays in the books.
G77_RARE void Gpu::take_back(Slot slot) {
    Line &l = lines_[slot];
    if (l.placed < 2 || !io_.read(slot_reg(slot, NextCommand))) return;
    io_.write(slot_reg(slot, NextCommand), SlotNone);
    // Moved up just before the write? Then the slot shows its mark. An older job can have had that mark too, and the slot may
    // show it for a moment while it takes over the first one (suspected, never seen: see Ends). So wait until something
    // runs, and ask for the address as well, or for the first one's good end, which may show late.
    Sample x = sample(slot);
    if (x.status != Active) {
        io_.delay_us(3);
        x = sample(slot);
    }
    if ((x.config >> MarkBit & 1) == l.mark(1) &&
        (x.head == (u32)l.at(1).job.chain || io_.read(JobRaw) & good_bit(slot)))
        return;
    l.placed = 1;
}
// Only an order, and only for this job: if another one is the current one by now, nothing happens [GPL].
G77_RARE void Gpu::order_stop(Slot slot, unsigned i) {
    Line &l = lines_[slot];
    io_.write(slot_reg(slot, SlotCommand), l.mark(i) ? SlotHardStop1 : SlotHardStop0);
    l.fly(i).phase = Phase::Told;
}
G77_RARE void Gpu::stop_space(unsigned as) {
    for (Slot slot : BothSlots) {
        Line &l = lines_[slot];
        // A waiting job would start by itself in an address space that is being switched off.
        if (l.placed == 2 && l.at(1).job.as == as) take_back(slot);
        for (unsigned i = 0; i < l.placed; i++)
            if (l.at(i).job.as == as && !l.fly(i).told()) order_stop(slot, i);
    }
}

void Gpu::mmu_interrupt() {
    const u32 raw = io_.read(MmuRaw) & fault_mask_;
    for (unsigned as = 0; as < 16; as++)
        if (raw & both(as)) switch_off(as);
}
void Gpu::ignore_faults() {
    fault_mask_ = 0;
    io_.write(MmuMask, 0);
}
void Gpu::gpu_interrupt() {
    const u32 raw = io_.read(GpuRaw);
    io_.write(GpuClear, raw & GpuFaults);
}

// ---- the watch -----------------------------------------------------------------------------------------
// A kept job (second_ended) that is alone: if its interrupt does not come, two quiet looks in a row end it.
G77_RARE void Gpu::end_kept(Slot slot) {
    Flight &f = lines_[slot].fly(0);
    // The interrupt bits last: an end between the reads shows there.
    const bool quiet = ended_well(io_.read(slot_reg(slot, SlotStatus)) & 0xff) &&
                       !io_.read(slot_reg(slot, NextCommand)) && !(io_.read(JobRaw) & both(slot));
    if (quiet && f.quiet) {
        ends_[slot].lost++;
        finish(slot, Done);
    } else
        f.quiet = quiet;
}
void Gpu::watch(u64 now_us, u64 limit_us) {
    if (dead_) return;
    if (!hung_) job_interrupt(); // a job that is over is not blamed
    if (hung_) return recover();
    for (Slot slot : BothSlots) {
        Line &l = lines_[slot];
        if (l.placed == 1 && l.fly(0).kept) end_kept(slot);
        if (!l.placed) continue;
        Flight &f = l.fly(0);
        const u64 limit = f.phase == Phase::Stopping ? limit_us / 8
                          : l.at(0).job.brief        ? limit_us / 4
                                                     : limit_us;
        if (f.phase == Phase::Fresh) {
            f.phase = Phase::Runs;
            f.since = now_us;
        } else if (f.phase == Phase::Told || now_us - f.since > limit) {
            if (f.phase == Phase::Stopping) return recover();
            // Told: once more. That cannot hurt, and the job may have been moving up at the first order.
            order_stop(slot, 0);
            f.phase = Phase::Stopping;
            f.since = now_us;
        }
    }
    start_ready();
}
G77_RARE void Gpu::end_everything() {
    for (Slot slot : BothSlots)
        while (lines_[slot].count)
            finish(slot, Terminated);
}
G77_RARE void Gpu::recover() {
    // Afterwards each job in the books of the hardware has begun, and no other has: none runs twice.
    for (Slot slot : BothSlots)
        take_back(slot);
    take_ends();
    resets_++;
    if (reset_and_power() != Error::None) {
        dead_ = true;
        return end_everything();
    }
    for (Slot slot : BothSlots) {
        Line &l = lines_[slot];
        while (l.placed)
            finish(slot, l.fly(0).told() ? Terminated : Lost);
    }
    start_ready();
}
} // namespace g77

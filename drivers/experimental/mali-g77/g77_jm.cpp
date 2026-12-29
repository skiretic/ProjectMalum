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
enum : u32 {
    StatusActive = 8,
    StatusIdle = 0
}; // seen on the device: idle after a job that ended well, not Done
enum : u32 { CommandNone = 0, CommandStart = 1, HardStop0 = 5, HardStop1 = 7 };

// Rare and never in a hurry: small instead of fast, as the kext has little room.
#define G77_RARE __attribute__((cold, minsize, noinline))

constexpr u32 js(unsigned slot, u32 reg) {
    return 0x1800 + slot * 0x80 + reg;
}
enum : u32 {
    JsHead = 0x00,
    JsConfig = 0x18,
    JsStatus = 0x24,
    JsHeadNext = 0x40,
    JsAffinityNext = 0x50,
    JsConfigNext = 0x58,
    JsCommand = 0x20,
    JsCommandNext = 0x60,
    JsFlushIdNext = 0x70
};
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
    if (dead_ || held_ || lies_ || hung_ || off_ || flush_.active || slots_[Fragment].count ||
        slots_[Vertex].count || !idle())
        return false;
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
    fill();
}
G77_RARE bool Gpu::halt() {
    halted_ = true;
    if (!dead_) {
        dead_ = true;
        (void)reset();
        end_all();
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
    if ((off_ || order_ & FlushAll) && !dead_) fill(); // jobs may wait for it
    return dead_ && stuck_ ? Flush::Stuck : Flush::Done;
}
G77_RARE void Gpu::flush_late(bool again) {
    if (!flush_.active || dead_ || resets_ != flush_.resets) return;
    if (again) return recover();
    // A job that waits for a translation holds the command up. It must not be there any more when the GPU is reset.
    if (io_.read(MmuRaw) & fault_mask_ & both(flush_.as)) switch_off(flush_.as);
    stop_jobs(flush_.as);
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
u32 Gpu::submit(Slot slot, const Job &job) {
    State &s = slots_[slot];
    if (dead_ || s.count == Queue || !job.chain) return 0;
    const u32 number = s.next_number++;
    s.ring[(s.head + s.count++) % Queue] = {job, number};
    fill();
    return number;
}

// For tests (FlushAll, Alone). The lock is held for as long as the MMU takes.
G77_RARE bool Gpu::may_start_alone(unsigned as) {
    if (slots_[Vertex].running || slots_[Fragment].running) return false;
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

// Two jobs per slot are in the hardware: the second starts without the CPU.
void Gpu::fill() {
    if (off_) switch_on();
    if (held_ || lies_) return;
    for (unsigned n = 0; n < Slots; n++) {
        State &s = slots_[n];
        const unsigned most = n == Vertex && order_ & OneVertexJob ? 1 : 2;
        while (s.running < most && s.running < s.count && !s.stopping) {
            const Queued &q = s.ring[(s.head + s.running) % Queue];
            if (off_ >> q.job.as & 1) break;
            if (q.job.after) {
                const State &o = slots_[q.job.after_slot];
                if ((int32_t)(o.finished - q.job.after) < 0) break;
                const u32 age = o.finished - q.job.after;
                if (!q.job.only_order && age < 64 && o.failed >> age & 1) {
                    if (s.running) break; // finishes in order
                    finish((Slot)n, Terminated);
                    n = ~0u; // others may wait for this one
                    break;
                }
            }
            if (io_.read(js(n, JsCommandNext)) != CommandNone) break;
            if (order_ & (FlushAll | Alone) && !may_start_alone(q.job.as))
                return; // an end, a flush or a reset comes back here
            u32 config = q.job.as | 8 << 16 | (q.number & 1) << 11;
            if (!q.job.keep_caches_before) config |= 3 << 8;
            if (!q.job.keep_caches_after) config |= 3 << 12;
            if (q.job.flush_id) config |= 1 << 14; // the start flush is skipped if one happened since
            io_.write(js(n, JsHeadNext), (u32)q.job.chain);
            io_.write(js(n, JsHeadNext) + 4, (u32)(q.job.chain >> 32));
            io_.write(js(n, JsAffinityNext), info_.shader);
            io_.write(js(n, JsAffinityNext) + 4, 0);
            io_.write(js(n, JsConfigNext), config);
            io_.write(js(n, JsFlushIdNext), q.job.flush_id);
            io_.write(js(n, JsCommandNext), CommandStart);
            s.running++;
        }
    }
}
void Gpu::finish(Slot slot, u32 status) {
    State &s = slots_[slot];
    const Queued q = s.ring[s.head];
    s.head = (s.head + 1) % Queue;
    s.count--;
    if (s.running) s.running--;
    s.finished = q.number;
    s.failed = s.failed << 1 | (status != Done);
    s.stopping = s.unsure = false;
    s.nothing_seen = 0;
    events_.job_finished(slot, q.number, q.job.cookie, status);
}

bool Gpu::idle() {
    for (unsigned n = 0; n < Slots; n++)
        if (slots_[n].running || io_.read(js(n, JsCommandNext)) != CommandNone ||
            io_.read(js(n, JsStatus)) == StatusActive)
            return false;
    return true;
}
Gpu::Sample Gpu::sample(unsigned n) {
    return {io_.read(js(n, JsStatus)), io_.read(js(n, JsHead)), io_.read(js(n, JsConfig)),
            io_.read(js(n, JsCommandNext))};
}
// Has the newest job in the hardware ended without a failure? Bit 11 of the configuration tells it from the one before.
bool Gpu::has_ended(const State &s, const Sample &x) const {
    const Queued &q = s.ring[(s.head + s.running - 1) % Queue];
    return x.next == CommandNone && (x.config >> 11 & 1) == (q.number & 1) &&
           (x.status == StatusIdle || x.status == Done);
}
// JobState says that both jobs of the slot have ended. Do its registers agree? They are read after the clear: a job that has
// not ended by then raises an interrupt of its own.
G77_RARE bool Gpu::second_runs(unsigned n) {
    State &s = slots_[n];
    Early e{};
    e.slot = (Slot)n, e.clock_khz = clock_khz_, e.clock_us = io_.now_us() - clock_at_;
    const Queued &first = s.ring[s.head], &second = s.ring[(s.head + 1) % Queue];
    e.number = second.number, e.first_chain = (u32)first.job.chain, e.chain = (u32)second.job.chain;
    bool early = false, ended = false;
    for (u32 i = 0; i < 3; i++) {
        if (i) io_.delay_us(i);
        e.at[e.looks++] = sample(n);
        ended = has_ended(s, e.at[i]);
        early |= !ended;
    }
    if (!early) return false;
    ends_[n].early++;
    early_ = e;
    return !ended;
}

void Gpu::job_interrupt() {
    // Two jobs per slot and what they let start: more rounds than these are left to the next interrupt.
    for (unsigned round = 0; round < 8; round++) {
        const u32 raw = io_.read(JobRaw) & (both(Fragment) | both(Vertex));
        if (!raw) return;
        // The report of a job that has failed must not be taken for one of the next job.
        if (raw >> 16 && io_.read(MmuRaw) & fault_mask_) mmu_interrupt();
        u32 failed_status[Slots] = {};
        bool next_waits[Slots] = {};
        for (unsigned n = 0; n < Slots; n++)
            if (raw >> (16 + n) & 1) {
                // A slot that failed starts nothing until the interrupt is cleared: take the next job back.
                failed_status[n] = io_.read(js(n, JsStatus));
                next_waits[n] = io_.read(js(n, JsCommandNext)) != CommandNone;
                io_.write(js(n, JsCommandNext), CommandNone);
            }
        io_.write(JobClear, raw);
        const u32 state = io_.read(JobState); // sampled by the clear: bit n runs, bit 16 + n waits
        // A job that failed after 'raw' was read no longer runs, but it is not done either: the next round ends it.
        const u32 late = io_.read(JobRaw) >> 16 & ~(raw >> 16);
        for (unsigned n = 0; n < Slots; n++) {
            State &s = slots_[n];
            if (!(raw & both(n))) continue;
            if (raw >> (16 + n) & 1) {
                while (s.running > (next_waits[n] ? 2u : 1u))
                    finish((Slot)n, Done);
                if (s.running) finish((Slot)n, failed_status[n]);
                s.running = 0; // the one that was taken back is first in the queue again
            } else {
                // Two jobs can end in one interrupt; what the slot still holds says how many did.
                unsigned left = (state >> n & 1) + (state >> (16 + n) & 1) + (late >> n & 1);
                const unsigned had = s.running;
                Ends &e = ends_[n];
                bool kept = false;
                if (had == 2 && !left) {
                    e.both++, e.both_at = io_.now_us();
                    if (second_runs(n) && order_ & AskSlot) left = 1, kept = true;
                }
                while (s.running > left)
                    finish((Slot)n, Done);
                if (kept) e.kept++, s.unsure = true;
                if (had == s.running) {
                    e.empty++;
                    const u64 us = e.both_at ? io_.now_us() - e.both_at : 0;
                    if (us > e.longest_us) e.longest_us = us;
                    e.both_at = 0;
                }
            }
        }
        fill();
    }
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
    for (unsigned n = 0; n < Slots; n++)
        l.slot[n] = {io_.read(js(n, JsStatus)), io_.read(js(n, JsHead)), io_.read(js(n, JsConfig)),
                     io_.read(js(n, JsCommandNext))};
    return l;
}

/* A page fault. The access waits for the MMU, and the job with it. On the device (2026-12-27) a hard stop and an update
 * with the same tables did not end such a job. So the address space is switched off, which refuses every access that
 * waits, and its jobs are stopped. It is switched on again when none of them is in the hardware any more; until then
 * its faults are of no interest. */
G77_RARE void Gpu::switch_off(unsigned as) {
    fault_looks_[0] = look(as);
    report(as);
    stop_jobs(as);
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
        bool used = flush_.active && flush_.as == as;
        for (const State &s : slots_)
            for (unsigned i = 0; i < s.running; i++)
                used |= s.ring[(s.head + i) % Queue].job.as == as;
        if (used) continue;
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
G77_RARE void Gpu::stop_jobs(unsigned as) {
    for (unsigned n = 0; n < Slots; n++) {
        State &s = slots_[n];
        if (!s.running || s.ring[s.head].job.as != as || s.stopping) continue;
        s.stopping = true;
        s.watched = 0; // watch() counts the time to react from now on
        io_.write(js(n, JsCommand), s.ring[s.head].number & 1 ? HardStop1 : HardStop0);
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

void Gpu::watch(u64 now_us, u64 limit_us) {
    if (dead_) return;
    if (hung_) return recover();
    job_interrupt(); // a lost interrupt must not look like a hang
    for (unsigned n = 0; n < Slots; n++) {
        State &s = slots_[n];
        // The interrupt that a kept job should have raised. Looked for after the sample, so that none is missed. Whatever the other
        // registers say: twice nothing in the slot and no interrupt is an end.
        if (s.unsure && s.running == 1) {
            const Sample x = sample(n);
            const bool nothing =
                x.status != StatusActive && x.next == CommandNone && !(io_.read(JobRaw) & both(n));
            s.nothing_seen = nothing ? s.nothing_seen + 1 : 0;
            if (s.nothing_seen >= 2) {
                ends_[n].lost++;
                finish((Slot)n, Done);
                fill();
            }
        }
        if (!s.running) {
            s.watched = 0;
            continue;
        }
        const u32 number = s.ring[s.head].number;
        const u64 limit = s.ring[s.head].job.brief ? limit_us / 4 : limit_us;
        if (s.watched != number) {
            s.watched = number;
            s.since_us = now_us;
        } else if (now_us - s.since_us > (s.stopping ? limit_us / 8 : limit)) {
            if (s.stopping) return recover();
            s.stopping = true;
            s.since_us = now_us; // it has an eighth of that to react
            io_.write(js(n, JsCommand), number & 1 ? HardStop1 : HardStop0);
        }
    }
}
G77_RARE void Gpu::end_all() {
    for (unsigned n = 0; n < Slots; n++)
        while (slots_[n].count)
            finish((Slot)n, Terminated);
}
G77_RARE void Gpu::recover() {
    resets_++;
    // The first job of each slot is lost. The second never started, or is run again. Only one that did not stop when it was
    // told to is to blame.
    for (unsigned n = 0; n < Slots; n++)
        if (slots_[n].running) {
            finish((Slot)n, slots_[n].stopping ? Terminated : Lost);
            slots_[n].running = 0;
        }
    if (reset_and_power() != Error::None) {
        dead_ = true;
        end_all();
        return;
    }
    fill();
}
} // namespace g77

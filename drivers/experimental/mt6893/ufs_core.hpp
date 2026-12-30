// SPDX-License-Identifier: MIT
#pragma once
/* UFS host controller core: start or takeover, the transfer and task lists, timeouts and recovery. No kernel
 * dependencies; tests/ufs_core_test.cpp runs it against a model of controller and device.
 *
 * The caller serialises every call but quiet() with one lock. poll() does all the work after a submission: it collects
 * finished requests, sends others again and recovers from errors.
 *
 * Host: rd(offset), wr(offset, value), now_us(), pause(us), nap(ms), sync() (a full barrier for normal and device memory),
 * is_ram(address, bytes) (whether the device may read and write there), can_restart() (whether a cold start works on this
 * machine) and note(text, a, b) (a line in the log). For a cold start, which mt6893_flashlink.hpp does: standard() (no
 * vendor's parts around the controller), rd_around(area, offset), wr_around(area, offset, value), firmware(operation, a, b),
 * show(text) (registers in the log) and gear() (the highest high-speed gear to use, 0 to stay in the slow mode).
 *
 * The device has a volatile write cache. If it is reset while that may hold data which was reported as written, this data
 * may be gone, and nobody but this driver knows: then writes and flushes fail from there on (writes_lost).
 *
 * Registers and layouts: ufs_proto.hpp. */

#include "mt6893_flashlink.hpp"
#include "ufs_guard.hpp"

namespace malum::ufs {

struct Memory {
    volatile uint8_t *va;
    uint64_t phys;
};
inline constexpr uint32_t kListBytes =
    4096u; /* transfer list, task list, data of this driver's own commands */
inline constexpr uint32_t kTaskListOffset = 2048u, kScratchOffset = 3072u;

inline void put_words(volatile uint8_t *to, const void *from, uint32_t bytes) noexcept {
    auto *t = reinterpret_cast<volatile uint32_t *>(to);
    const auto *f = static_cast<const uint8_t *>(from);
    for (uint32_t i = 0u; i < bytes / 4u; ++i, f += 4)
        t[i] = uint32_t{f[0]} | (uint32_t{f[1]} << 8) | (uint32_t{f[2]} << 16) | (uint32_t{f[3]} << 24);
}
inline void get_words(void *to, const volatile uint8_t *from, uint32_t bytes) noexcept {
    const auto *f = reinterpret_cast<const volatile uint32_t *>(from);
    auto *t = static_cast<uint8_t *>(to);
    for (uint32_t i = 0u; i < bytes / 4u; ++i, t += 4) {
        const uint32_t v = f[i];
        t[0] = static_cast<uint8_t>(v);
        t[1] = static_cast<uint8_t>(v >> 8);
        t[2] = static_cast<uint8_t>(v >> 16);
        t[3] = static_cast<uint8_t>(v >> 24);
    }
}

template <class Host> class Controller {
  public:
    static constexpr uint64_t kTransferTimeoutUs = 10000000u, kFlushTimeoutUs = 30000000u,
                              kBusyLimitUs = 10000000u;
    static constexpr uint32_t kAttempts = 4u, kMaxRestarts = 4u;

    enum class SlotState : uint8_t { Free, Owned, Waiting, Issued, Done };
    struct Slot {
        SlotState state;
        bool write, flush, fua, ok;
        uint32_t segments, bytes; /* what its segment table holds */
        uint64_t digest;          /* of its segments, to compare with what lies in memory at last */
        uint32_t attempts;
        uint64_t since, first, again; /* sent, first sent, to be sent */
        uint64_t mark;                /* flush: the writes that it covers */
    };

    Host host{};
    Policy policy{};
    Slot slots[kMaxSlots]{};
    uint32_t slot_count = 0u; /* for the caller; one more is kept for this driver's own commands */
    bool dead = false;        /* no more requests; all were completed with an error */
    bool stuck = false; /* and the controller may still write to memory: requests in it are never completed */
    bool writes_lost = false;
    /* For a test of the recovery on a real device: poll() resets the controller once, as after a fatal error, at the first moment
     * when requests are with the device and all written data is stored. So the link starts anew under load, and nothing is lost. */
    bool provoke_reset = false;
    uint32_t refused = 0u, resets = 0u, retries = 0u, link_errors = 0u;
    const char *why = ""; /* the last failure of start() and identify() */

    /* Before anything else. The memory is zeroed, 4 KiB aligned and not cached. */
    void set_memory(Memory list, Memory descriptors) noexcept {
        list_ = list;
        descriptors_ = descriptors;
    }

    /* Continue on the link that somebody else started, or start it anew if this machine can, or if `anew` in any case. */
    bool start(bool anew = false) noexcept {
        const uint32_t cap = host.rd(kRegCap);
        const uint32_t n = cap_slots(cap);
        if (cap == 0u || cap == ~0u || n < 2u) return fail("the controller does not answer");
        if ((cap & kCap64Bit) == 0u && ((list_.phys | descriptors_.phys) >> 32) != 0u)
            return fail("the controller has no 64-bit addresses");
        slot_count = n - 1u;
        if (!anew && (host.rd(kRegHce) & 1u) != 0u && (host.rd(kRegHcs) & kHcsDevicePresent) != 0u) {
            if (stop_lists() && begin()) return true;
            host.note("the running link cannot be used", host.rd(kRegHcs), host.rd(kRegTrlDoorbell));
        }
        if (!cold_start_allowed(host.can_restart()))
            return disable() ? fail("no running link to take over") : fail("cannot stop it");
        return start_anew();
    }

    /* PHY and reference clock ready, before start() resets the device for the first time: if they do not come, it is left
     * alone. A controller that is still on goes without, since its link has both. */
    bool wake() noexcept {
        if (!cold_start_allowed(host.can_restart())) return false;
        Port port{*this};
        return (host.rd(kRegHce) & 1u) != 0u || mt6893_flashlink::FlashLink<Port>{port}.surroundings_ready();
    }

    /* Find the one unit with the data: the largest that is not a boot unit. */
    bool identify(uint8_t (&inquiry)[kInquiryBytes]) noexcept {
        const uint64_t scratch = list_.phys + kScratchOffset; /* not cached, as the lists */
        const volatile uint8_t *const scratch_va = list_.va + kScratchOffset;
        uint8_t found = kNoUnit;
        Unit best{};
        bool tie = false;
        for (uint8_t lun = 0u; lun < kMaxUnits; ++lun) {
            uint8_t d[kMaxDescriptorBytes + 1u] = {};
            Unit unit{};
            const uint32_t len = read_descriptor(kDescUnit, lun, d);
            if (len == 0u || !parse_unit(d, len, lun, unit) || !unit.enabled) continue;
            host.note("unit (number, boot ID)", lun, unit.boot_id);
            host.note("  blocks, write protection", unit.blocks, unit.write_protect);
            if (unit.boot_id != 0u) continue;
            tie = found != kNoUnit && unit.blocks == best.blocks;
            if (found != kNoUnit && unit.blocks <= best.blocks) continue;
            found = lun;
            best = unit;
        }
        if (found == kNoUnit || tie) return fail("no unit is clearly the one with the data");
        if (best.block_shift != 12u || best.blocks < 64u || best.blocks > (1ULL << 32))
            return fail("the unit has an unsupported size");
        if (!unit_ready(found)) return fail("the unit does not become ready");
        uint8_t capacity[kCapacityBytes];
        if (run(command_upiu(own(), found, Direction::ToHost, kCapacityBytes, kReadCapacity10),
                Direction::ToHost, scratch, kCapacityBytes) != Outcome::Ok)
            return fail("READ CAPACITY failed");
        get_words(capacity, scratch_va, kCapacityBytes);
        if (get32(capacity) != best.blocks - 1u || get32(capacity + 4) != kBlockBytes)
            return fail("the unit's descriptor and its capacity differ");
        if (run(inquiry_upiu(own(), found), Direction::ToHost, scratch, kInquiryBytes) != Outcome::Ok)
            return fail("INQUIRY failed");
        get_words(inquiry, scratch_va, kInquiryBytes);
        if (inquiry[0] != 0u) return fail("the unit is not a disk");
        policy.blocks = best.blocks;
        policy.unit_writable = best.write_protect == 0u && best.memory_type == 0u;
        policy.unit = found;
        return true;
    }

    /* The device's version, for the log. 0 if it does not say. */
    uint32_t device_version() noexcept {
        uint8_t d[kMaxDescriptorBytes + 1u] = {};
        return read_descriptor(kDescDevice, 0u, d) >= 18u ? get16(d + 16) : 0u;
    }

    /* An attribute of this end of the link, ~0 if it cannot be read. */
    uint32_t link_attribute(uint32_t id) noexcept {
        uint32_t value = 0u;
        return uic(kUicGet, id << 16, 0u, &value) ? value : ~0u;
    }

    /* A slot for the caller, or -1. */
    int acquire() noexcept {
        if (dead) return -1;
        for (uint32_t i = 0u; i < slot_count; ++i)
            if (slots[i].state == SlotState::Free) {
                slots[i] = {};
                slots[i].state = SlotState::Owned;
                return static_cast<int>(i);
            }
        return -1;
    }
    void release(int i) noexcept { slots[i].state = SlotState::Free; }

    /* Only for the owner of slot i, without the lock: where its data lies. */
    bool add_segment(int i, uint64_t phys, uint32_t bytes) noexcept {
        Slot &slot = slots[i];
        if (slot.segments >= kMaxSegments || slot.bytes > kMaxRequestBytes || (phys & 3u) != 0u ||
            (bytes & 3u) != 0u || bytes == 0u || bytes > kMaxSegmentBytes)
            return false;
        const Segment s{static_cast<uint32_t>(phys), static_cast<uint32_t>(phys >> 32), 0u, bytes - 1u};
        put_words(descriptor(static_cast<uint32_t>(i)) + kSegmentsOffset + slot.segments * sizeof(Segment),
                  &s, sizeof(s));
        slot.digest = digest(slot.digest, s);
        ++slot.segments;
        slot.bytes += bytes;
        return true;
    }

    /* False: not sent, and the slot is still the caller's. The segments must hold exactly these blocks. */
    bool submit(int i, bool write, bool fua, uint64_t lba, uint32_t blocks) noexcept {
        const auto tag = static_cast<uint32_t>(i);
        if (dead || blocks == 0u || blocks > kMaxRequestBytes / kBlockBytes || lba > UINT32_MAX) return false;
        if (write && (writes_lost || !policy.may_write(lba, blocks))) return false;
        Slot &s = slots[tag];
        s.write = write;
        s.fua = fua;
        prepare(tag, read_write_upiu(tag, policy.unit, write, fua, static_cast<uint32_t>(lba), blocks),
                write ? Direction::ToDevice : Direction::ToHost);
        return send(tag);
    }
    /* Everything written before this call. */
    bool submit_flush(int i) noexcept {
        const auto tag = static_cast<uint32_t>(i);
        if (dead || writes_lost) return false;
        slots[tag].flush = true;
        slots[tag].mark = written_;
        prepare(tag, command_upiu(tag, policy.unit, Direction::None, 0u, kSynchronizeCache10),
                Direction::None);
        return send(tag);
    }

    /* Returns the slots that are done, each until its release(). */
    uint32_t poll() noexcept {
        if (!stuck && !dead) {
            const uint32_t is = host.rd(kRegIs);
            if (is != 0u)
                host.wr(kRegIs, is); /* before the doorbell is read: what finishes later interrupts again */
            const uint32_t doorbell = host.rd(kRegTrlDoorbell);
            host.sync();
            bool reset = (is & kIsFatal) != 0u;
            const uint32_t open = issued(); /* some may just have ended; recover() sends them again as well */
            if (provoke_reset && written_ == flushed_ && open != 0u) {
                provoke_reset = false;
                host.note("A RESET ON PURPOSE (requests with the device, resets before)", open, resets);
                recover();
                return finished();
            }
            if ((is & kIsUicError) != 0u) reset = read_link_errors() || reset;
            for (uint32_t t = 0u; t < slot_count; ++t)
                if (slots[t].state == SlotState::Issued && (doorbell & (1u << t)) == 0u && !finish(t))
                    reset = true;
            if (reset) {
                host.note("reset after interrupt status, host status", is, host.rd(kRegHcs));
                recover();
            } else {
                look_at_clock();
            }
        }
        return finished();
    }
    uint32_t finished() const noexcept {
        uint32_t done = 0u;
        for (uint32_t t = 0u; t < slot_count; ++t)
            if (slots[t].state == SlotState::Done) done |= 1u << t;
        return done;
    }

    /* Requests that are with the device or have to be sent again. */
    uint32_t pending() const noexcept {
        uint32_t n = 0u;
        for (uint32_t t = 0u; t < slot_count; ++t)
            n += slots[t].state == SlotState::Issued || slots[t].state == SlotState::Waiting ? 1u : 0u;
        return n;
    }

    /* Those that are with the device. */
    uint32_t issued() const noexcept {
        uint32_t n = 0u;
        for (uint32_t t = 0u; t < slot_count; ++t)
            n += slots[t].state == SlotState::Issued ? 1u : 0u;
        return n;
    }

    uint32_t slots_in_use() const noexcept {
        uint32_t n = 0u;
        for (uint32_t t = 0u; t < slot_count; ++t)
            n += slots[t].state != SlotState::Free ? 1u : 0u;
        return n;
    }

    void arm() noexcept {
        if (!dead) host.wr(kRegIe, kIeWanted);
    }
    /* In the interrupt handler, without the lock. The read makes sure the line has fallen. */
    void quiet() noexcept {
        host.wr(kRegIe, 0u);
        (void)host.rd(kRegIe);
    }

    /* Stop for good, for example when nothing on this unit may be used. */
    bool shut_down() noexcept {
        dead = true;
        return stop_lists();
    }

  private:
    Memory list_{}, descriptors_{};
    uint32_t gear_ = ~0u;        /* the highest to try in a cold start; lower after one that did not work */
    uint32_t failed_gear_ = ~0u; /* the one in use at the last reset */
    uint64_t written_ = 0u, flushed_ = 0u; /* writes completed, and those of them that a flush covered */

    uint32_t own() const noexcept { return slot_count; }
    volatile uint8_t *descriptor(uint32_t tag) const noexcept {
        return descriptors_.va + tag * kDescriptorBytes;
    }
    uint64_t descriptor_phys(uint32_t tag) const noexcept {
        return descriptors_.phys + tag * kDescriptorBytes;
    }
    volatile uint8_t *entry(uint32_t tag) const noexcept { return list_.va + tag * sizeof(TransferEntry); }

    bool fail(const char *text) noexcept {
        why = text;
        return false;
    }

    template <class Done> bool wait(uint64_t us, Done done) noexcept {
        const uint64_t start = host.now_us();
        for (;;) {
            const uint64_t elapsed = host.now_us() - start;
            if (done()) return true;
            if (elapsed >= us) return false;
            if (elapsed < 1000u)
                host.pause(2u);
            else
                host.nap(1u);
        }
    }

    void prepare(uint32_t tag, const Upiu &u, Direction dir) noexcept {
        put_words(descriptor(tag), &u, sizeof(u));
        const TransferEntry e = transfer_entry(descriptor_phys(tag), dir, slots[tag].segments);
        put_words(entry(tag), &e, sizeof(e));
    }

    /* The only place that rings the transfer doorbell. What counts is what lies in memory for the controller. */
    bool ring(uint32_t tag) noexcept {
        const uint8_t none[64] = {};
        put_words(descriptor(tag) + kResponseOffset, none, sizeof(none));
        const uint32_t invalid = kOcsInvalid;
        put_words(entry(tag) + 8, &invalid, 4u);
        host.sync();
        TransferEntry e{};
        Upiu u{};
        get_words(&e, entry(tag), sizeof(e));
        get_words(&u, descriptor(tag), sizeof(u));
        const char *no =
            refuse(e, u, tag, descriptor_phys(tag), slots[tag].segments, slots[tag].bytes, policy);
        if (!no) no = refuse_segments(tag);
        if (!no && writes_lost && u.byte[0] == kCommand && u.byte[16] == kWrite10)
            no = "a write after a lost one";
        if (!no && (host.rd(kRegTrlDoorbell) & (1u << tag)) != 0u) no = "a tag in use";
        if (no) {
            ++refused;
            host.note(no, u.byte[16], get32(u.byte + 18));
            return false;
        }
        host.wr(kRegTrlDoorbell, 1u << tag);
        return true;
    }

    static uint64_t digest(uint64_t so_far, const Segment &s) noexcept {
        constexpr uint64_t odd = 0x9E3779B97F4A7C15ULL;
        so_far = (so_far ^ s.address ^ (uint64_t{s.address_high} << 32)) * odd;
        so_far = (so_far ^ (so_far >> 32) ^ s.reserved ^ (uint64_t{s.bytes_minus_1} << 32)) * odd;
        return so_far ^ (so_far >> 32);
    }

    /* The segment table as it lies in memory: the entries that add_segment() put there, all in RAM, and none in the lists,
     * which only the controller itself uses. This driver's own commands have a place there. */
    const char *refuse_segments(uint32_t tag) const noexcept {
        const Slot &slot = slots[tag];
        const volatile uint8_t *at = descriptor(tag) + kSegmentsOffset;
        const uint64_t own_data = list_.phys + kScratchOffset;
        const auto touches = [](uint64_t a, uint64_t a_bytes, uint64_t b, uint64_t b_bytes) {
            return a < b + b_bytes && b < a + a_bytes;
        };
        uint64_t found = 0u;
        for (uint32_t i = 0u; i < slot.segments; ++i, at += sizeof(Segment)) {
            Segment s{};
            get_words(&s, at, sizeof(s));
            if (const char *no = refuse(s)) return no;
            const uint64_t phys = (uint64_t{s.address_high} << 32) | s.address,
                           bytes = s.bytes_minus_1 + 1ULL;
            if (!host.is_ram(phys, bytes)) return "A SEGMENT OUTSIDE RAM";
            const bool in_lists =
                touches(phys, bytes, list_.phys, kListBytes) ||
                touches(phys, bytes, descriptors_.phys, kMaxSlots * uint64_t{kDescriptorBytes});
            if (in_lists && !(tag == own() && phys == own_data && bytes <= kListBytes - kScratchOffset))
                return "a segment in the driver's lists";
            found = digest(found, s);
        }
        return found == slot.digest ? nullptr : "a segment table that changed";
    }

    bool send(uint32_t tag) noexcept {
        Slot &s = slots[tag];
        s.since = host.now_us();
        if (s.first == 0u) s.first = s.since;
        if (!ring(tag)) return false;
        s.state = SlotState::Issued;
        return true;
    }

    void complete(Slot &s, bool ok) noexcept {
        s.ok = ok && !((s.write || s.flush) && writes_lost);
        s.state = SlotState::Done;
        if (s.ok && s.write && !s.fua) ++written_;
        if (s.ok && s.flush && s.mark > flushed_) flushed_ = s.mark;
        if (!ok && s.flush) lose("a cache flush failed");
    }

    void again(Slot &s, uint64_t delay_us) noexcept {
        ++retries;
        s.state = SlotState::Waiting;
        s.again = host.now_us() + delay_us;
    }

    void lose(const char *text) noexcept {
        if (writes_lost || written_ == flushed_) return;
        writes_lost = true;
        host.note(text, written_, flushed_);
        host.note("written data may be lost: NO MORE WRITES", 0u, 0u);
    }

    Outcome verdict(uint32_t tag, uint8_t expected) noexcept {
        TransferEntry e{};
        alignas(4) uint8_t r[64];
        get_words(&e, entry(tag), sizeof(e));
        get_words(r, descriptor(tag) + kResponseOffset, sizeof(r));
        const Outcome o =
            judge(e.word[2], r, expected, expected == kResponse ? unit_of(tag) : uint8_t{0}, tag);
        if (o != Outcome::Ok && o != Outcome::Busy && expected == kResponse) {
            host.note("request (tag, controller status)", tag, e.word[2] & 0xFFu);
            host.note("  response, sense", get32(r + 4), (uint64_t{r[36]} << 16) | get16(r + 46));
        }
        return o;
    }
    uint8_t unit_of(uint32_t tag) const noexcept {
        uint32_t first = 0u;
        get_words(&first, descriptor(tag), 4u);
        return static_cast<uint8_t>(first >> 16);
    }

    /* The controller is done with a request. False: it needs a reset. */
    bool finish(uint32_t tag) noexcept {
        Slot &s = slots[tag];
        switch (verdict(tag, kResponse)) {
        case Outcome::Ok:
            complete(s, true);
            return true;
        case Outcome::Busy:
            if (host.now_us() - s.first > kBusyLimitUs)
                complete(s, false);
            else
                again(s, 2000u);
            return true;
        case Outcome::Reset:
            lose("the device was reset");
            [[fallthrough]];
        case Outcome::Attention:
            if (++s.attempts >= kAttempts)
                complete(s, false);
            else
                again(s, 0u);
            return true;
        case Outcome::Failed:
            complete(s, false);
            return true;
        case Outcome::Broken:
            break;
        }
        return retry_after_abort(tag);
    }

    /* Before a tag is used again, the device must have forgotten it: a late answer would go to the new request. */
    bool retry_after_abort(uint32_t tag) noexcept {
        Slot &s = slots[tag];
        if (run_task(Task::Abort, tag) != kTaskComplete) return false;
        if ((host.rd(kRegTrlDoorbell) & (1u << tag)) != 0u) {
            host.wr(kRegTrlClear, ~(1u << tag));
            if (!wait(100000u, [&] { return (host.rd(kRegTrlDoorbell) & (1u << tag)) == 0u; })) return false;
        }
        if (++s.attempts >= kAttempts)
            complete(s, false);
        else
            again(s, 0u);
        return true;
    }

    void look_at_clock() noexcept {
        const uint64_t now = host.now_us();
        for (uint32_t t = 0u; t < slot_count && !dead; ++t) {
            Slot &s = slots[t];
            if (s.state == SlotState::Waiting && now >= s.again) {
                if (!send(t)) complete(s, false);
            } else if (s.state == SlotState::Issued && now >= s.since &&
                       now - s.since > (s.flush ? kFlushTimeoutUs : kTransferTimeoutUs)) {
                host.note("request timed out (tag, doorbell)", t, host.rd(kRegTrlDoorbell));
                if (!retry_after_abort(t)) recover();
            }
        }
    }

    /* True if the errors need a reset. Reading clears them. */
    bool read_link_errors() noexcept {
        const uint32_t pa = host.rd(kRegUecPa), dl = host.rd(kRegUecDl), n = host.rd(kRegUecN),
                       t = host.rd(kRegUecT), dme = host.rd(kRegUecDme);
        ++link_errors;
        if (link_errors <= 16u || (link_errors & (link_errors - 1u)) == 0u) {
            host.note("link errors (adapter, data link)", pa, dl);
            host.note("  network and transport, DME", (uint64_t{n} << 32) | t, dme);
        }
        return (dl >> 31) != 0u && (dl & kUecDlPaInit) != 0u;
    }

    bool disable() noexcept {
        host.wr(kRegIe, 0u);
        host.wr(kRegHce, 0u);
        return wait(100000u, [&] { return (host.rd(kRegHce) & 1u) == 0u; });
    }

    void limit_gear() noexcept {
        if (gear_ > kMaxGear) gear_ = host.gear() < kMaxGear ? host.gear() : kMaxGear;
    }

    /* Reset the controller and send again what was with the device. Every restart also resets the device, so a link that
     * fails again and again is given up. If it fails twice at the same gear, the next restart uses half of it. */
    void recover() noexcept {
        ++resets;
        if (!disable()) {
            /* It could still write to the buffers of the requests, so they cannot be given back. */
            stuck = dead = true;
            host.note("the controller cannot be stopped", host.rd(kRegHcs), host.rd(kRegTrlDoorbell));
            return;
        }
        lose("the controller was reset");
        for (uint32_t t = 0u; t < slot_count; ++t) {
            Slot &s = slots[t];
            if (s.state != SlotState::Issued) continue;
            if (++s.attempts >= kAttempts)
                complete(s, false);
            else
                again(s, 0u);
        }
        if (resets > kMaxRestarts) {
            host.note("the link failed too often, resets", resets, 0u);
        } else if (cold_start_allowed(host.can_restart())) {
            limit_gear();
            if (gear_ == failed_gear_ && gear_ != 0u) {
                gear_ /= 2u;
                host.note("a lower gear, since the last one failed twice (old, new)", failed_gear_, gear_);
            } else {
                failed_gear_ = gear_;
            }
            /* The device reports its reset once, to the first command. Requests must not see it: it would look like a
             * second one, after writes that came back since. */
            if (start_anew() && (policy.unit == kNoUnit || unit_ready(policy.unit))) {
                host.note("the link was started again, resets", resets, 0u);
                return;
            }
            host.note(why, host.rd(kRegHcs), 0u);
        }
        host.note("no more requests", resets, 0u);
        (void)disable();
        dead = true;
        lose("the device is gone");
        for (uint32_t t = 0u; t < slot_count; ++t)
            if (slots[t].state == SlotState::Waiting) complete(slots[t], false);
    }

    /* End what a former owner of the controller has running, so that nothing uses its memory any more. */
    bool stop_lists() noexcept {
        host.wr(kRegIe, 0u);
        const auto idle = [&] { return (host.rd(kRegTrlDoorbell) | host.rd(kRegTmlDoorbell)) == 0u; };
        if (!wait(1000000u, idle)) {
            host.note("requests of the former system never ended", host.rd(kRegTrlDoorbell),
                      host.rd(kRegTmlDoorbell));
            return false; /* the device may still answer them: only a reset helps */
        }
        host.wr(kRegTrlRun, 0u);
        host.wr(kRegTmlRun, 0u);
        host.wr(kRegIs, host.rd(kRegIs));
        return true;
    }

    /* The link is up and the lists are stopped: make them ours and ask the device for a sign of life. */
    bool begin() noexcept {
        host.wr(kRegIntAggr, 0u);
        const uint64_t tasks = list_.phys + kTaskListOffset;
        host.wr(kRegTrlBase, static_cast<uint32_t>(list_.phys));
        host.wr(kRegTrlBaseHigh, static_cast<uint32_t>(list_.phys >> 32));
        host.wr(kRegTmlBase, static_cast<uint32_t>(tasks));
        host.wr(kRegTmlBaseHigh, static_cast<uint32_t>(tasks >> 32));
        if (host.rd(kRegTrlBase) != static_cast<uint32_t>(list_.phys) ||
            host.rd(kRegTrlBaseHigh) != static_cast<uint32_t>(list_.phys >> 32))
            return fail("the controller does not take the list's address");
        constexpr uint32_t ready = kHcsTransferReady | kHcsTaskReady | kHcsUicReady;
        if (!wait(100000u, [&] { return (host.rd(kRegHcs) & ready) == ready; }))
            return fail("the lists are not ready");
        host.wr(kRegTmlRun, 1u);
        host.wr(kRegTrlRun, 1u);
        return answers() || fail("the device does not answer");
    }

    bool answers() noexcept {
        Upiu nop{};
        nop.byte[3] = static_cast<uint8_t>(own());
        for (uint32_t i = 0u; i < 10u; ++i)
            if (run(nop, Direction::None, 0u, 0u) == Outcome::Ok) return true;
        return false;
    }

    /* After a reset the first command gets a unit attention. */
    bool unit_ready(uint8_t lun) noexcept {
        Outcome o = Outcome::Busy;
        for (uint32_t i = 0u; i < 100u && o != Outcome::Ok; ++i) {
            if (i != 0u) host.nap(o == Outcome::Busy ? 10u : 1u);
            o = run(command_upiu(own(), lun, Direction::None, 0u, kTestUnitReady), Direction::None, 0u, 0u);
        }
        return o == Outcome::Ok || fail("the unit does not become ready");
    }

    /* What mt6893_flashlink.hpp is given. Its requests and link commands go through ring() and uic() like all others, so the
     * guard sees every one. A standard controller (QEMU's) has nothing around it: there the vendor's registers, resets, PHY
     * and firmware are only pretended, and no attribute is set. */
    class Port {
      public:
        using Area = mt6893_flashlink::Area;
        explicit Port(Controller &core) noexcept : c_(core) {}

        uint32_t read(Area area, uint32_t offset) noexcept {
            if (is_standard(area, offset)) return c_.host.rd(offset);
            if (c_.host.standard()) return area == Area::controller ? kClockRuns : 0u;
            return c_.host.rd_around(area, offset);
        }
        void write(Area area, uint32_t offset, uint32_t value) noexcept {
            if (is_standard(area, offset))
                c_.host.wr(offset, value);
            else if (!c_.host.standard())
                c_.host.wr_around(area, offset, value);
        }
        uint64_t firmware(uint32_t operation, uint32_t a, uint32_t b) noexcept {
            const uint64_t answer = c_.host.standard() ? 0u : c_.host.firmware(operation, a, b);
            if (answer != 0u)
                c_.host.note("a firmware call was refused (operation, answer)", operation, answer);
            return answer;
        }

        bool own_attribute(uint32_t number, uint32_t &value) noexcept {
            value = 0u;
            if (c_.host.standard()) return true;
            const bool ok = c_.uic(kUicGet, number << 16, 0u, &value);
            if (number == kPaLocalVersion) c_.host.note("version of this end (answered, value)", ok, value);
            return ok;
        }
        bool device_attribute(uint32_t number, uint32_t &value) noexcept {
            return c_.uic(kUicPeerGet, number << 16, 0u, &value);
        }
        bool set_own_attribute(uint32_t number, uint32_t value) noexcept {
            return c_.host.standard() || c_.uic(kUicSet, number << 16, value, nullptr);
        }
        bool start_link() noexcept { return c_.uic(kUicLinkStartup, 0u, 0u, nullptr); }

        bool open_lists() noexcept { return c_.begin(); }
        bool device_replies() noexcept { return c_.answers(); }
        bool ask_device_to_start() noexcept {
            uint8_t ignored = 0u;
            return c_.start_flag(Query::SetFlag, ignored);
        }
        bool device_still_starting(bool &yes) noexcept {
            uint8_t flag = 1u;
            const bool answered = c_.start_flag(Query::ReadFlag, flag);
            yes = flag != 0u;
            return answered;
        }

        uint64_t now_us() noexcept { return c_.host.now_us(); }
        void spin_us(uint32_t us) noexcept { c_.host.pause(us); }
        void sleep_ms(uint32_t ms) noexcept { c_.host.nap(ms); }
        /* Said before the device's reset, once between the link's start and the change of speed, and after a failure: the
         * moments at which the registers are worth a look. */
        void say(const char *text, uint32_t a, uint32_t b) noexcept {
            c_.host.note(text, a, b);
            c_.host.show("  registers (enable, status)");
        }

      private:
        static constexpr uint32_t kVendorRegisters = 0x100u, kClockRuns = 3u;
        static constexpr bool is_standard(Area area, uint32_t offset) noexcept {
            return area == Area::controller && offset < kVendorRegisters;
        }
        Controller &c_;
    };

    /* fDeviceInit, the only flag that the guard lets anyone set. Without a good answer the same question goes out again,
     * which does no harm. */
    bool start_flag(Query what, uint8_t &value) noexcept {
        for (uint32_t tries = 3u; tries != 0u; --tries) {
            if (run(query_upiu(own(), what, kFlagDeviceInit, 0u), Direction::None, 0u, 0u) != Outcome::Ok)
                continue;
            uint8_t last[4]; /* bytes 20 to 23 of the answer; the flag is in the last one */
            get_words(last, descriptor(own()) + kResponseOffset + 20u, sizeof(last));
            value = last[3];
            return true;
        }
        return false;
    }

    /* Resets the device and brings everything up, with lower gears if need be. The next start uses the limit that this one
     * ended with. */
    bool start_anew() noexcept {
        if (!cold_start_allowed(host.can_restart())) return fail("this build does not start a link");
        limit_gear();
        Port port{*this};
        policy.cold_start = true;
        const mt6893_flashlink::Result result = mt6893_flashlink::FlashLink<Port>{port}.start_fresh(gear_);
        policy.cold_start = false;
        gear_ = result.next_limit;
        if (result.controller_stuck) stuck = dead = true; /* it knows the lists, which stay where they are */
        host.show(result.up ? "with the link (enable, status)" : "after the failed start (enable, status)");
        return result.up || fail(result.trouble);
    }

    /* The only place that writes the command register. */
    bool uic(uint32_t command, uint32_t arg1, uint32_t arg3, uint32_t *value) noexcept {
        if (!uic_allowed(command, arg1, arg3, policy.cold_start)) {
            ++refused;
            host.note("a link command that is not on the list", command, (uint64_t{arg1} << 32) | arg3);
            return false;
        }
        if (!wait(500000u, [&] { return (host.rd(kRegHcs) & kHcsUicReady) != 0u; })) return false;
        host.wr(kRegIs, kIsUicDone);
        host.wr(kRegUicArg1, arg1);
        host.wr(kRegUicArg2, 0u);
        host.wr(kRegUicArg3, arg3);
        host.wr(kRegUicCmd, command);
        if (!wait(500000u, [&] { return (host.rd(kRegIs) & kIsUicDone) != 0u; })) return false;
        host.wr(kRegIs, kIsUicDone);
        const uint32_t result = host.rd(kRegUicArg2) & 0xFFu;
        if (value) *value = host.rd(kRegUicArg3);
        return result == 0u;
    }

    /* One of this driver's own commands. Only while no request of the caller is with the device. */
    Outcome run(const Upiu &u, Direction dir, uint64_t data, uint32_t bytes) noexcept {
        const uint32_t tag = own();
        slots[tag] = {};
        if (bytes != 0u && !add_segment(static_cast<int>(tag), data, bytes)) return Outcome::Failed;
        prepare(tag, u, dir);
        if (!ring(tag)) return Outcome::Failed;
        const uint64_t limit = u.byte[0] == kNopOut ? 100000u : 1500000u;
        if (!wait(limit, [&] { return (host.rd(kRegTrlDoorbell) & (1u << tag)) == 0u; })) {
            /* Once cleared, a late answer cannot be told from the next command's: they are all harmless to repeat. */
            host.wr(kRegTrlClear, ~(1u << tag));
            (void)wait(100000u, [&] { return (host.rd(kRegTrlDoorbell) & (1u << tag)) == 0u; });
            return Outcome::Broken;
        }
        host.wr(kRegIs, kIsTransferDone);
        host.sync();
        const uint8_t expected = u.byte[0] == kNopOut    ? kNopIn
                                 : u.byte[0] == kCommand ? kResponse
                                                         : kQueryResponse;
        return verdict(tag, expected);
    }

    uint32_t read_descriptor(uint8_t idn, uint8_t index, uint8_t (&out)[kMaxDescriptorBytes + 1u]) noexcept {
        if (run(query_upiu(own(), Query::ReadDescriptor, idn, index), Direction::None, 0u, 0u) != Outcome::Ok)
            return 0u;
        alignas(4) uint8_t r[kUpiuBytes];
        const volatile uint8_t *response = descriptor(own()) + kResponseOffset;
        get_words(r, response, sizeof(r));
        const uint32_t len = get16(r + 10);
        if (len == 0u || len > kMaxDescriptorBytes) return 0u;
        get_words(out, response + kUpiuBytes, sizeof(out));
        return len;
    }

    /* Returns the device's answer, or ~0. The task list has one user, so its first entry is enough. */
    uint32_t run_task(Task function, uint32_t tag) noexcept {
        volatile uint8_t *const at = list_.va + kTaskListOffset;
        TaskEntry t = task_entry(function, policy.unit, tag, own());
        put_words(at, &t, sizeof(t));
        host.sync();
        get_words(&t, at, sizeof(t));
        if (const char *no = refuse(t, policy)) {
            ++refused;
            host.note(no, tag, 0u);
            return ~0u;
        }
        host.wr(kRegTmlDoorbell, 1u);
        if (!wait(1000000u, [&] { return (host.rd(kRegTmlDoorbell) & 1u) == 0u; })) {
            host.wr(kRegTmlClear, ~1u);
            return ~0u;
        }
        host.wr(kRegIs, kIsTaskDone);
        host.sync();
        get_words(&t, at, sizeof(t));
        const uint8_t *r = t.response.byte;
        if ((t.word[2] & 0xFFu) != kOcsSuccess || (r[0] & 0x3Fu) != kTaskResponse || r[6] != 0u) return ~0u;
        return get32(r + 12);
    }
};

} // namespace malum::ufs

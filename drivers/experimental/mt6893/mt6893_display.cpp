/* The MT6893's overlays: turns WindowServer's landscape pictures into the hidden one of two panel buffers, flips when a
 * frame has ended, and moves the pointer on its own layer. mt6893_display_proto.hpp has the logic and the registers.
 *
 * Who runs what:
 *   - WindowServer's thread, in show(): hands a picture over. It waits only while the picture before it is still being
 *     copied.
 *   - copier(): has the GPU turn the picture into the hidden buffer, sleeps meanwhile, and asks for a flip. Without a GPU, or for a
 *     picture of another size, it compares with the last picture itself and turns what changed. Also tells clients about shown swaps.
 *   - The frame interrupt of RDMA0: writes the registers. Without a working interrupt, or without the hardware (QEMU,
 *     where the "registers" are a page of RAM that a test tool reads), frame_thread() does the same.
 * g_lock is a spin lock with interrupts off. It guards g_scanout and everything in State. */

#include "mt6893_display.hpp"
#include "mt6893_gpu_client.hpp"
#include "mt6893_load_log.hpp"

#include "../../../boards/experimental/retroid-pocket-4-pro/boot/ramlog.h"
#include "rotate.h"
#include "irq_kernel.hpp"

namespace malum::mt6893_display {
namespace {

constexpr uint32_t kFrameUs = 16642u;
constexpr uint32_t kLateUs =
    100000u; /* no frame end for this long: the interrupt is missing, or the stream stands */
constexpr uint32_t kPollUs = 1000u;
constexpr uint32_t kLastPitch = kWidth * 4u;
constexpr uint32_t kBgra = 0x42475241u, kRgba16f = 0x52476841u; /* 'BGRA', 'RGhA' */

struct Told {
    Shown swap;
    bool waits_for_copy; /* else it is on the glass with the next frame */
    uint64_t time;       /* end of the frame before the one that shows it, 0: not yet */
};
constexpr uint32_t kTold = 32u;

struct State {
    KernelWait wait;
    MmioRegion regs;
    IOService *node;
    ShownFn shown;
    uint8_t *panel;    /* the three framebuffers, write-combined */
    uint64_t panel_at; /* their physical address */
    LastPicture last;
    uint64_t *line; /* one converted row */
    CursorPicture *shape;
    IOLock *cursor_lock; /* move_cursor() is not reentrant */
    MmioRegion ram_log;  /* the once-a-second look at the display in cave.S, taken over */
    bool simulated, interrupt, started;
    FrameRest rest;

    Picture picture; /* handed over, not copied yet; release != nullptr: there is one */
    bool copying;
    uint32_t picture_id;
    Damage missed[kBuffers];
    bool whole_next; /* nothing of the desktop is on the panel yet */
    Told *told;      /* kTold of them */
    uint32_t told_count;
    uint64_t frame_time;
    uint64_t pictures, whole, pixels, moves, shapes, late, same, compare_us, turn_us, by_gpu, hand_us, gpu_us;
    uint32_t report_s; /* malum_display_stats=SECONDS: print the load that often */
    uint32_t events;   /* changes with everything a thread may wait for */
};
State g{};
Scanout<MmioRegion> g_scanout{};

struct Guard {
    bool interrupts;
    Guard() noexcept : interrupts(g.wait.lock()) {}
    ~Guard() noexcept { g.wait.unlock(interrupts); }
    Guard(const Guard &) = delete;
    Guard &operator=(const Guard &) = delete;
};

uint64_t absolute_now() noexcept {
    uint64_t t = 0u;
    kpi_clock_get_uptime(&t);
    return t;
}

void changed_locked() noexcept {
    ++g.events;
}
void wake() noexcept {
    g.wait.wake(&g.events);
}

/* Sleep until ready() or the time is up. ready() runs under the lock. */
template <class Ready> bool wait_for(uint32_t limit_us, Ready ready) noexcept {
    const uint64_t start = now_usec();
    for (;;) {
        uint32_t seen;
        {
            Guard guard;
            if (ready()) return true;
            seen = g.events;
        }
        const uint64_t spent = now_usec() - start;
        if (spent >= limit_us) return false;
        const bool waiting = g.wait.prepare(&g.events, static_cast<uint32_t>(limit_us - spent));
        bool same;
        {
            Guard guard;
            same = seen == g.events;
        }
        if (!same) wake(); /* it happened before prepare(): do not sleep through it */
        if (waiting) g.wait.block();
    }
}

/* Something needs the end of a frame. */
void frames_needed_locked() noexcept {
    if (g.rest.needed()) g_scanout.interrupt_on();
}

/* A frame has ended: interrupt context, or frame_thread(). True: somebody has to know. A still screen wakes nobody. */
bool frame_end_locked() noexcept {
    g.frame_time = absolute_now();
    bool news = g_scanout.commit() || !g.started;
    for (uint32_t i = 0u; i < g.told_count; ++i)
        if (!g.told[i].waits_for_copy && !g.told[i].time) {
            g.told[i].time = g.frame_time;
            news = true;
        }
    if (news) changed_locked();
    return news;
}

void note_in_ram_log_locked() noexcept {
    if (!g.ram_log.valid() || g_scanout.frames % 60u != 0u) return;
    auto *field = reinterpret_cast<volatile uint64_t *>(const_cast<uint8_t *>(g.ram_log.raw()));
    uint64_t now = 0u;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
    field[RL_CHECKS / 8] = field[RL_CHECKS / 8] + 1u;
    field[RL_FRAMES / 8] = field[RL_FRAMES / 8] + 1u;
    field[RL_FRAME_AT / 8] = now;
    field[RL_SCANOUT / 8] = g.regs.rd32(kOvl0_2l + ovl_address(kDesktopLayer));
}

void frame_interrupt(OSObject *, void *, IOService *, int) noexcept {
    bool news = false;
    {
        Guard guard;
        if (g_scanout.frame_ended()) {
            news = frame_end_locked();
            note_in_ram_log_locked();
        }
    }
    if (news) wake();
}

/* Frame ends without the interrupt: every 16.6 ms in QEMU, else by looking at the status every millisecond. */
void frame_thread(void *) noexcept {
    (void)make_current_thread_realtime(kFrameUs, 500u);
    uint64_t period = 0u, next = absolute_now();
    kpi_nanoseconds_to_absolutetime(static_cast<uint64_t>(g.simulated ? kFrameUs : kPollUs) * 1000u, &period);
    IOLock *lock = kpi_IOLockAlloc();
    if (!lock) return;
    static uint8_t never;
    for (;;) {
        next += period;
        const uint64_t now = absolute_now();
        if (next < now) next = now;
        kpi_IOLockLock(lock);
        (void)kpi_IOLockSleepDeadline(lock, &never, next, kThreadUnint);
        kpi_IOLockUnlock(lock);
        if (g.simulated) {
            Guard guard;
            g.regs.wr32(kRdma0 + kRdmaIntStatus, kFrameEnd);
        }
        bool news = false;
        {
            Guard guard;
            const bool ended = g_scanout.frame_ended();
            if (g.simulated) g.regs.wr32(kRdma0 + kRdmaIntStatus, 0u); /* RAM does not clear itself */
            if (ended) {
                news = frame_end_locked();
                note_in_ram_log_locked();
            }
        }
        if (news) wake();
    }
}

bool one_to_one(const Picture &p) noexcept {
    return p.source.width == static_cast<int32_t>(kWidth) && p.source.height == static_cast<int32_t>(kHeight);
}

/* Row y of the screen in the panel's format, from a scaled or oddly placed picture. */
const uint32_t *scaled_row(const Picture &p, int32_t y) noexcept {
    const uint32_t sy = static_cast<uint32_t>(p.source.y) +
                        static_cast<uint32_t>(y) * static_cast<uint32_t>(p.source.height) / kHeight;
    const uint8_t *row = p.image.pixels + static_cast<uint64_t>(sy) * p.image.pitch;
    auto *out = reinterpret_cast<uint32_t *>(g.line);
    for (uint32_t x = 0u; x < kWidth; ++x) {
        const uint32_t sx =
            static_cast<uint32_t>(p.source.x) + x * static_cast<uint32_t>(p.source.width) / kWidth;
        out[x] = p.format == kBgra ? reinterpret_cast<const uint32_t *>(row)[sx]
                                   : g.last.table->pixel(reinterpret_cast<const uint64_t *>(row)[sx]);
    }
    return out;
}

/* Keep the picture, and find out what is new in it. */
Damage take_over(const Picture &p) noexcept {
    const Rect all{0, 0, static_cast<int32_t>(kWidth), static_cast<int32_t>(kHeight)};
    const uint32_t texel = p.format == kBgra ? 4u : 8u;
    if (!one_to_one(p) || (p.image.pitch & 7u) || (static_cast<uint32_t>(p.source.x) * texel & 7u))
        return g.last.update(all, false, [&](int32_t y) { return scaled_row(p, y); });
    return g.last.update(p.has_dirty ? p.dirty : all, p.format != kBgra, [&](int32_t y) {
        return p.image.pixels + static_cast<uint64_t>(p.source.y + y) * p.image.pitch +
               static_cast<uint32_t>(p.source.x) * texel;
    });
}

void turn(uint32_t buffer, const Damage &damage) noexcept {
    const rotation to{g.last.pixels, g.panel + kBufferAt[buffer], kLastPitch, kPanelPitch, kWidth, kHeight};
    for (uint32_t i = 0u; i < damage.count; ++i) {
        const Rect r = damage.rects[i];
        rotate_rect(&to, static_cast<uint32_t>(r.x), static_cast<uint32_t>(r.y),
                    static_cast<uint32_t>(r.width), static_cast<uint32_t>(r.height));
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void tell_shown() noexcept {
    for (;;) {
        Shown swap;
        {
            Guard guard;
            if (!g.told_count || !g.told[0].time) return;
            swap = g.told[0].swap;
            swap.time = g.told[0].time;
            --g.told_count;
            for (uint32_t i = 0u; i < g.told_count; ++i)
                g.told[i] = g.told[i + 1u];
        }
        g.shown(swap);
    }
}

/* What the last seconds cost. A still screen should print zeros. */
void report_load() noexcept {
    static uint64_t at, pictures, whole, pixels, moves, shapes, same, compare_us, turn_us, by_gpu, hand_us,
        gpu_us;
    static uint64_t frames, gaps[kGaps];
    const uint64_t now = now_usec();
    if (!g.report_s || now - at < g.report_s * 1000000ull) return;
    klog("[MT6893-DISP] %llu s: %llu pictures (%llu without a dirty rectangle, %llu with nothing new) "
         "compared in %llu "
         "us, %llu kpixels turned in %llu us, %llu by the GPU after %llu us of CPU in %llu us, pointer %llu "
         "moves %llu shapes, late %llu\n",
         (now - at) / 1000000u, g.pictures - pictures, g.whole - whole, g.same - same,
         g.compare_us - compare_us, (g.pixels - pixels) / 1000u, g.turn_us - turn_us, g.by_gpu - by_gpu,
         g.hand_us - hand_us, g.gpu_us - gpu_us, g.moves - moves, g.shapes - shapes, g.late);
    uint64_t refreshes, gap[kGaps];
    {
        Guard guard;
        refreshes = g_scanout.frames - frames;
        frames = g_scanout.frames;
        for (uint32_t i = 0u; i < kGaps; ++i) {
            gap[i] = g_scanout.gaps[i] - gaps[i];
            gaps[i] = g_scanout.gaps[i];
        }
    }
    klog("[MT6893-DISP] %llu refreshes; pictures shown 1 refresh after the one before: %llu, 2: %llu, 3: "
         "%llu, 4 or more: "
         "%llu\n",
         refreshes, gap[0], gap[1], gap[2], gap[3]);
    load_log::Text t;
    const auto add = [&t](const char *what, uint64_t value) {
        t.word(what);
        t.number(value);
    };
    add("pictures ", g.pictures - pictures);
    add(", same ", g.same - same);
    add(", ms to compare ", (g.compare_us - compare_us) / 1000u);
    add(", to turn ", (g.turn_us - turn_us) / 1000u);
    add(", kpixels ", (g.pixels - pixels) / 1000u);
    add("; by GPU ", g.by_gpu - by_gpu);
    add(", us of CPU ", g.hand_us - hand_us);
    add(", ms asleep ", (g.gpu_us - gpu_us) / 1000u);
    add("; refreshes ", refreshes);
    add(", gaps ", gap[0]);
    for (uint32_t i = 1u; i < kGaps; ++i)
        add("/", gap[i]);
    load_log::keep(t.get());
    load_log::count_picture(g.pictures - pictures);
    mt6893_gpu::report_load(now - at, g.pictures - pictures);
    at = now;
    pictures = g.pictures;
    whole = g.whole;
    pixels = g.pixels;
    moves = g.moves;
    shapes = g.shapes;
    turn_us = g.turn_us;
    same = g.same;
    compare_us = g.compare_us;
    by_gpu = g.by_gpu;
    hand_us = g.hand_us;
    gpu_us = g.gpu_us;
}

/* The picture is copied: swaps up to it are on the glass with the next frame, and show() may return. */
void finish_locked() noexcept {
    for (uint32_t i = 0u; i < g.told_count; ++i)
        g.told[i].waits_for_copy = false;
    ++g.pictures;
    g.copying = false;
    changed_locked();
}

/* A buffer to draw into. While both are in use, one is on screen and the other waits for the end of the frame. */
int32_t take_buffer() noexcept {
    int32_t buffer = -1;
    if (wait_for(kLateUs, [&] { return (buffer = g_scanout.free_buffer()) >= 0; })) return buffer;
    Guard guard; /* the stream stands still or its interrupt is lost: nobody else will write the registers */
    ++g.late;
    (void)g_scanout.commit();
    return g_scanout.free_buffer();
}

/* The whole picture into the hidden buffer, which it returns; -1: the CPU has to do it. The GPU starts when it has drawn what
 * WindowServer sent before. */
int32_t turn_by_gpu(const Picture &p) noexcept {
    if (!p.map || !one_to_one(p) || !mt6893_gpu::can_turn()) return -1;
    const int32_t buffer = take_buffer();
    const uint64_t started = now_usec();
    uint64_t handed_over = started;
    const uint32_t texel = p.format == kBgra ? 4u : 8u;
    const bool turned = mt6893_gpu::turn(
        {static_cast<IOSurface *>(p.surface),
         static_cast<uint64_t>(p.source.y) * p.image.pitch + static_cast<uint32_t>(p.source.x) * texel,
         p.image.pitch, p.format != kBgra, g.panel_at, 3u * kBufferStep, kBufferAt[buffer], kPanelPitch},
        handed_over);
    g.hand_us += handed_over - started;
    g.gpu_us += now_usec() - handed_over;
    /* The CPU's copy of the picture is old now, and so may be both buffers when it has to go on. */
    g.whole_next = true;
    Guard guard;
    for (auto &d : g.missed)
        d.all();
    return turned ? buffer : -1;
}

void copier(void *) noexcept {
    (void)make_current_thread_realtime(kFrameUs, 8000u);
    uint64_t frames = 0u;
    for (;;) {
        const bool work =
            wait_for(10u * kLateUs, [] { return g.copying || (g.told_count && g.told[0].time); });
        auto look = FrameRest::Look::Nothing;
        if (g.interrupt) {
            Guard guard;
            const bool idle =
                !g_scanout.on && !g_scanout.on_next && g_scanout.next < 0 && !g.copying && !g.told_count;
            look = g.rest.look(!work, g_scanout.frames != frames, idle);
            if (look == FrameRest::Look::SwitchOff) g_scanout.interrupt_off();
        }
        if (look == FrameRest::Look::Stopped) {
            g.interrupt = false;
            klog("[MT6893-DISP] the frame interrupt has stopped: polling\n");
            (void)kpi_IOCreateThread(frame_thread, nullptr);
        }
        frames = g_scanout.frames;
        tell_shown();
        report_load();
        if (!work) mt6893_gpu::turn_idle();
        {
            Guard guard;
            if (!g.copying) continue;
        }
        if (const int32_t buffer = turn_by_gpu(g.picture); buffer >= 0) {
            g.picture.release(g.picture.surface, g.picture.mapping);
            {
                Guard guard;
                g_scanout.flip(buffer);
                finish_locked();
                ++g.by_gpu;
            }
            wake();
            continue;
        }
        const uint64_t started = now_usec();
        if (g.whole_next) g.picture.has_dirty = false; /* the last picture here is an older one */
        Damage changed;
        if (!g.picture.map || g.picture.map(g.picture)) {
            if (g.picture.own_view)
                cpu_cache_clean_inv(const_cast<uint8_t *>(g.picture.image.pixels),
                                    g.picture.image.pitch * g.picture.image.height);
            changed = take_over(g.picture);
        }
        g.picture.release(g.picture.surface, g.picture.mapping);
        const uint64_t compared = now_usec();
        g.compare_us += compared - started;
        const bool same = !changed.count && !g.whole_next;
        g.whole_next = false;
        if (same) { /* nothing to turn; the swap counts as shown with the next frame */
            Guard guard;
            finish_locked();
            ++g.same;
        } else {
            Damage damage;
            const int32_t buffer = take_buffer();
            {
                Guard guard;
                for (auto &d : g.missed)
                    d.join(changed);
                damage = g.missed[buffer];
                g.missed[buffer] = Damage{};
            }
            const uint64_t ready = now_usec();
            turn(static_cast<uint32_t>(buffer), damage);
            g.turn_us += now_usec() - ready;
            Guard guard;
            g_scanout.flip(buffer);
            g.pixels += static_cast<uint64_t>(damage.pixels());
            finish_locked();
        }
        wake();
    }
}

void remember_locked(const Shown &swap, bool waits_for_copy) noexcept {
    frames_needed_locked();
    if (g.told_count == kTold) { /* nobody is told for a while (display off): drop the oldest */
        --g.told_count;
        for (uint32_t i = 0u; i < g.told_count; ++i)
            g.told[i] = g.told[i + 1u];
    }
    g.told[g.told_count++] = Told{swap, waits_for_copy, 0u};
}

bool node_words(IORegistryEntry *entry, const char *name, uint64_t *out, uint32_t count) noexcept {
    OSObject *prop = kpi_IORegistryEntry_copyProperty(entry, name);
    if (!prop) return false;
    const bool ok = kpi_OSMetaClassBase_metaCast(prop, "OSData") &&
                    kpi_OSData_getLength(prop) == count * sizeof(uint64_t);
    if (ok) mem_copy(out, kpi_OSData_getBytesNoCopy(prop), count * sizeof(uint64_t));
    kpi_OSObject_release(prop);
    return ok;
}

/* The registers as the bootloader's or Linux's display driver leaves them. */
void simulate_registers() noexcept {
    for (uint32_t at = 0u; at < kRegsSize; at += 4u)
        g.regs.wr32(at, 0u);
    g.regs.wr32(kOvl0 + kOvlEnable, 1u);
    g.regs.wr32(kOvl0_2l + kOvlEnable, 1u);
    g.regs.wr32(kOvl0_2l + kOvlLayers, 1u);
    g.regs.wr32(kOvl0_2l + ovl_con(kDesktopLayer), kConArgb8888 | kConOpaque);
    g.regs.wr32(kOvl0_2l + ovl_size(kDesktopLayer), kPanelHeight << 16 | kPanelWidth);
}

uint8_t *map_panel(uint64_t physical) noexcept {
    auto *memory = kpi_IOMemoryDescriptor_withPhysicalAddress(physical, 3u * kBufferStep, kIODirectionInOut);
    auto *map = memory ? kpi_IOMemoryDescriptor_map(memory, kIOMapWriteCombineCache) : nullptr;
    if (memory) kpi_OSObject_release(reinterpret_cast<const OSObject *>(memory));
    return map ? reinterpret_cast<uint8_t *>(kpi_IOMemoryMap_getVirtualAddress(map))
               : nullptr; /* mapped for good */
}

} // namespace

IOService *provider() noexcept {
    return g.node;
}

bool start(ShownFn shown) noexcept {
    if (g.started) return true;
    IORegistryEntry *entry = kpi_IOBSDRegistryEntryForDeviceTree(kNode);
    if (!entry) return false;
    /* Registers, their size; framebuffers, their size; the RAM console's page. Physical addresses. */
    uint64_t place[5]{};
    if (!node_words(entry, "malum-memory", place, 5u) || place[1] != kRegsSize ||
        place[3] < 3u * kBufferStep || place[2] + place[3] > 1ull << 32) {
        klog("[MT6893-DISP] off: %s does not say where the display is\n", kNode);
        return false;
    }
    OSObject *simulated = kpi_IORegistryEntry_copyProperty(entry, "malum-simulated");
    g.simulated = simulated != nullptr;
    if (simulated) kpi_OSObject_release(simulated);
    g.node = reinterpret_cast<IOService *>(const_cast<OSObject *>(
        kpi_OSMetaClassBase_metaCast(reinterpret_cast<const OSObject *>(entry), "IOService")));
    if (!g.node || !g.wait.init() || !g.regs.map(place[0], kRegsSize)) return false;
    if (g.simulated) simulate_registers();
    g_scanout.hw = &g.regs;
    g_scanout.base = static_cast<uint32_t>(place[2]);
    if (!g_scanout.usable()) {
        klog("[MT6893-DISP] off: the display does not run as expected (enable %#x %#x, layers %#x, size %#x, "
             "con %#x)\n",
             g.regs.rd32(kOvl0 + kOvlEnable), g.regs.rd32(kOvl0_2l + kOvlEnable),
             g.regs.rd32(kOvl0_2l + kOvlLayers), g.regs.rd32(kOvl0_2l + ovl_size(0u)),
             g.regs.rd32(kOvl0_2l + ovl_con(0u)));
        return false;
    }
    g.panel = map_panel(place[2]);
    g.panel_at = place[2];
    g.last.pixels = static_cast<uint32_t *>(kpi_IOMallocData(static_cast<size_t>(kLastPitch) * kHeight));
    g.last.halves = static_cast<uint64_t *>(kpi_IOMallocData(static_cast<size_t>(kWidth) * kHeight * 8u));
    g.line = static_cast<uint64_t *>(kpi_IOMallocData(kLastPitch));
    auto *table = static_cast<HalfTable *>(kpi_IOMallocData(sizeof(HalfTable)));
    g.last.table = table;
    g.shape = static_cast<CursorPicture *>(kpi_IOMallocData(sizeof(CursorPicture)));
    g.cursor_lock = kpi_IOLockAlloc();
    g.told = static_cast<Told *>(kpi_IOMallocData(kTold * sizeof(Told)));
    if (!g.panel || !g.last.pixels || !g.last.halves || !table || !g.line || !g.shape || !g.cursor_lock ||
        !g.told) {
        klog("[MT6893-DISP] off: no memory\n");
        return false;
    }
    mem_zero(g.shape, sizeof(CursorPicture));
    g.shown = shown;
    if (!kpi_PE_parse_boot_argn("malum_display_stats", &g.report_s, sizeof(g.report_s))) g.report_s = 0u;
    table->fill();
    mem_zero(g.last.pixels, static_cast<size_t>(kLastPitch) * kHeight);
    g.whole_next = true;
    for (auto &d : g.missed)
        d.all();
    if (place[4] && g.ram_log.map(place[4], kHostPageSize)) {
        /* Its reader clears the same status bits: from now on this driver counts the frames for it. */
        auto *field = reinterpret_cast<volatile uint64_t *>(const_cast<uint8_t *>(g.ram_log.raw()));
        field[RL_DISP_VA / 8] = 0u;
        field[RL_DISP_PA / 8] = 0u;
        __asm__ volatile("dsb sy" ::: "memory");
    }

    bool threads = kpi_IOCreateThread(copier, nullptr) != nullptr;
    if (!g.simulated) {
        IOService *nub = take_interrupt(kNode, 0, frame_interrupt, nullptr);
        if (nub) {
            {
                Guard guard;
                g_scanout.interrupt_on();
            }
            g.interrupt = wait_for(kLateUs, [] { return g_scanout.frames >= 3u; });
            if (!g.interrupt) {
                Guard guard;
                g_scanout.interrupt_off();
            }
            if (!g.interrupt) give_back_interrupt(nub, 0);
        }
    }
    if (!g.interrupt) threads = kpi_IOCreateThread(frame_thread, nullptr) != nullptr && threads;
    g.started = threads;
    klog("[MT6893-DISP] %ux%u, turned to the panel; frame ends come from %s\n", kWidth, kHeight,
         g.interrupt   ? "the interrupt"
         : g.simulated ? "a clock (no display hardware)"
                       : "polling: the interrupt does not come");
    return threads;
}

bool can_show(const Picture &p) noexcept {
    const uint32_t bytes = p.format == kBgra ? 4u : p.format == kRgba16f ? 8u : 0u;
    return bytes && (p.image.pixels || p.map) && p.source.fits(p.image.width, p.image.height) &&
           !(p.image.pitch % bytes) && !(reinterpret_cast<uintptr_t>(p.image.pixels) % 8u) &&
           static_cast<uint64_t>(p.image.width) * bytes <= p.image.pitch &&
           static_cast<uint64_t>(p.image.pitch) * p.image.height <= p.image.bytes && p.image.width <= 8192u &&
           p.image.height <= 8192u;
}

IOReturn show(const Picture &picture, const Shown &swap) noexcept {
    if (!g.started || !can_show(picture)) {
        picture.release(picture.surface, picture.mapping);
        return g.started ? kIOReturnUnsupported : kIOReturnNotReady;
    }
    const auto take = [&] {
        if (g.copying) return false;
        g.picture = picture;
        if (!picture.has_dirty) ++g.whole;
        g.copying = true;
        remember_locked(swap, true);
        changed_locked();
        return true;
    };
    if (!wait_for(1000000u, take)) {
        picture.release(picture.surface, picture.mapping);
        return kIOReturnBusy;
    }
    wake();
    /* The next one waits here, not in the copier: when this returns, the picture before is no longer read. */
    return kIOReturnSuccess;
}

IOReturn move_cursor(const display::scanout::Image &image, const SwapLayer &layer,
                     const Shown &swap) noexcept {
    if (!g.started) return kIOReturnNotReady;
    IOReturn result = kIOReturnSuccess;
    kpi_IOLockLock(g.cursor_lock);
    const auto drawn = g.shape->draw(image, layer.source, layer.destination.width, layer.destination.height);
    if (drawn == CursorPicture::refused) {
        result = kIOReturnBadArgument;
    } else {
        Cursor c;
        {
            Guard guard;
            c = g_scanout.cursor_next;
            if (drawn == CursorPicture::changed) c.bank = g_scanout.free_bank();
        }
        if (drawn == CursorPicture::changed) {
            const rotation turn{g.shape->pixels,
                                g.panel + c.bank * kBufferStep + kCursorAt,
                                kCursorPitch,
                                kCursorPitch,
                                static_cast<uint32_t>(g.shape->width),
                                static_cast<uint32_t>(g.shape->height)};
            rotate_rect(&turn, 0u, 0u, turn.width, turn.height);
            __asm__ volatile("dsb sy" ::: "memory");
        }
        c.visible = true;
        c.rect = {layer.destination.x, layer.destination.y, g.shape->width, g.shape->height};
        Guard guard;
        g_scanout.cursor_next = c;
        ++(drawn == CursorPicture::changed ? g.shapes : g.moves);
        remember_locked(swap, false);
    }
    kpi_IOLockUnlock(g.cursor_lock);
    return result;
}

void hide_cursor(const Shown &swap) noexcept {
    if (!g.started) return;
    Guard guard;
    g_scanout.cursor_next.visible = false;
    remember_locked(swap, false);
}

void nothing_new(const Shown &swap) noexcept {
    if (!g.started) return;
    Guard guard;
    remember_locked(swap, false);
}

void set_power(bool on) noexcept {
    if (!g.started) return;
    Guard guard;
    g_scanout.on_next = on;
    frames_needed_locked();
}

void rest(bool allowed) noexcept {
    if (!g.started) return;
    Guard guard;
    g.rest.allow(allowed);
    if (!allowed) frames_needed_locked();
}

bool is_on() noexcept {
    if (!g.started) return true;
    Guard guard;
    return g_scanout.on_next;
}

Statistics statistics() noexcept {
    Guard guard;
    return {
        g_scanout.frames, g_scanout.flips, g_scanout.underflows, g.pictures, g.pixels, g.moves,   g.shapes,
        g.late,           g.same,          g.compare_us,         g.turn_us,  g.by_gpu, g.hand_us, g.gpu_us,
        g.interrupt};
}

void show_console() noexcept {
    if (!g.started) return;
    Guard guard;
    g_scanout.cursor_next.visible = false;
    if (g_scanout.next < 0) g_scanout.flip(kConsoleBuffer);
    frames_needed_locked();
}

} // namespace malum::mt6893_display
